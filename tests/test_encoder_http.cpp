// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder HTTP API (spec §7). Every server here listens on 127.0.0.1 on a free port; the
// engine runs without PTP on the loopback interface, and the only stream server is 127.0.0.1.
#ifdef BAM_WITH_CODECS
#include <doctest/doctest.h>
#include <httplib.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include "bam/auth.hpp"
#include "bam/encoder/data_dir.hpp"
#include "bam/encoder/engine.hpp"
#include "bam/encoder/http_server.hpp"
#include "bam/encoder/icecast.hpp"  // testing::base64
#include "bam/encoder/paths.hpp"
#include "bam/encoder/version.hpp"
#include "bam/http/guard.hpp"
#include "bam/log.hpp"
#include "bam/platform/process.hpp"
#include "bam/platform/tcp.hpp"
#include "bam/platform/time.hpp"
#include "bam/sdp.hpp"
#include "http_attack.hpp"
#include "test_util.hpp"
#ifdef BAM_FAKE_STEREOTOOL_PATH
#include "../encoder/src/stereotool_api.hpp"  // the parameter indices (the fake's values)
#include "fake_stereotool/fake_control.hpp"
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#endif

namespace be = bam::encoder;
namespace bp = bam::platform;
using json = nlohmann::json;
using namespace http_attack;

namespace {

constexpr const char* kLoopback = "127.0.0.1";
constexpr const char* kPassword = "tajnehaslo1";

std::string unique_path(const char* tag) {
  static int n = 0;
  return std::string("bam_enc_") + tag + "_" + std::to_string(bp::current_pid()) + "_" + std::to_string(++n) + ".json";
}

bool exists(const std::string& path) { return std::ifstream(path).good(); }

std::string loopback_sdp(const std::string& name, const std::string& group, uint16_t port) {
  bam::SdpStream s;
  s.session_name = name;
  s.origin_address = kLoopback;
  s.multicast_address = group;
  s.ttl = 1;
  s.port = port;
  s.payload_type = 98;
  s.encoding = bam::Encoding::L24;
  s.sample_rate = 48000;
  s.channels = 2;
  s.ptime_ms = 1.0;
  s.frames_per_packet = 48;
  return bam::generate_sdp(s, 1, 1);
}

// A station as the panel sends it. Its stream goes to 127.0.0.1:1, where nothing listens.
json station_json(const std::string& name, bool enabled, const std::string& password, const std::string& mount = "/radio.mp3") {
  return {{"name", name},
          {"enabled", enabled},
          {"inputs", json::array({{{"enabled", true},
                                   {"sdp", loopback_sdp("Wejscie", "239.69.230.1", 15230)},
                                   {"gain_db", 0},
                                   {"delay_s", 0},
                                   {"latency_us", 20000}}})},
          {"streams", json::array({{{"enabled", true},
                                    {"codec", "mp3"},
                                    {"bitrate_kbps", 128},
                                    {"sample_rate", 44100},
                                    {"host", kLoopback},
                                    {"port", 1},
                                    {"mount", mount},
                                    {"user", "source"},
                                    {"password", password}}})}};
}

be::EncoderEngineOptions http_engine_options(const std::string& stereotool_dir, const std::string& crash_marker = "") {
  be::EncoderEngineOptions o;
  o.enable_ptp = false;
  o.aes67_require_ptp = false;  // tests send at once, on loopback only
  o.enable_sap = false;
  o.stereotool_dir = stereotool_dir;  // empty: no presets folder
  o.crash_marker_path = crash_marker;  // empty: no crash-loop guard
  return o;
}

struct Fixture {
  std::string config_path = unique_path("http");
  be::EncoderEngine engine;
  std::unique_ptr<be::EncoderHttpServer> server;
  std::unique_ptr<httplib::Client> client;
  httplib::Headers auth;

  explicit Fixture(const std::string& stereotool_dir = "", const std::string& crash_marker = "")
      : engine(http_engine_options(stereotool_dir, crash_marker)) {
    be::EncoderConfig cfg = be::default_encoder_config();
    cfg.interface_ip = kLoopback;  // tests never join groups on a real network
    cfg.http_bind = kLoopback;
    cfg.http_bind_icecast = false;  // the product default follows the Icecast card; these tests bind 127.0.0.1 themselves
    std::string err;
    REQUIRE(be::save_config_file(config_path, cfg, &err));
    REQUIRE_MESSAGE(engine.start(cfg, &err), err);
    server = std::make_unique<be::EncoderHttpServer>(engine, config_path);
    REQUIRE_MESSAGE(server->start(kLoopback, 0, &err), err);
    REQUIRE(server->port() != 0);
    client = std::make_unique<httplib::Client>(kLoopback, server->port());
    client->set_read_timeout(10, 0);
  }
  ~Fixture() {
    server->stop();
    engine.stop();
    std::remove(config_path.c_str());
    std::remove((config_path + ".tmp").c_str());
    // backups of an import: "<config>.bak-<date>-<time>" next to it
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path path(config_path);
    const fs::path dir = path.parent_path().empty() ? fs::path(".") : path.parent_path();
    for (const auto& e : fs::directory_iterator(dir, ec))
      if (e.path().filename().string().rfind(path.filename().string() + ".bak-", 0) == 0) fs::remove(e.path(), ec);
  }
  void take_cookie(const httplib::Result& r) {
    REQUIRE(r);
    const std::string c = r->get_header_value("Set-Cookie");
    REQUIRE(!c.empty());
    auth = {{"Cookie", c.substr(0, c.find(';'))}};
  }
  void setup_and_login() {
    auto r = client->Post("/api/setup", json{{"password", kPassword}}.dump(), "application/json");
    REQUIRE(r);
    REQUIRE(r->status == 200);
    take_cookie(r);
  }
  json get(const std::string& path, int expect = 200) {
    auto r = client->Get(path, auth);
    REQUIRE(r);
    CHECK_MESSAGE(r->status == expect, path << ": " << r->body);
    return json::parse(r->body);
  }
  httplib::Result put(const std::string& path, const json& body) { return client->Put(path, auth, body.dump(), "application/json"); }
  httplib::Result post(const std::string& path, const json& body) { return client->Post(path, auth, body.dump(), "application/json"); }
  json file() { return json::parse(read_file(config_path)); }
  std::string cookie() const { return auth.begin()->second; }
};

}  // namespace

TEST_CASE("encoder HTTP: login, sessions and 401 without a session") {
  Fixture f;

  auto health = f.client->Get("/api/health");
  REQUIRE(health);
  CHECK(health->status == 200);
  const json h = json::parse(health->body);
  CHECK(h["service"] == "ok");
  CHECK(h["product"] == "Bounce Encoder");
  CHECK(h["version"] == "1.7.0");

  const json state = json::parse(f.client->Get("/api/auth-state")->body);
  CHECK(state["password_set"] == false);
  CHECK(state["logged_in"] == false);
  CHECK(state["local"] == true);

  // everything else under /api/ needs a session
  for (const char* path : {"/api/config", "/api/status", "/api/codecs", "/api/logs", "/api/interfaces"}) {
    auto r = f.client->Get(path);
    REQUIRE(r);
    CHECK_MESSAGE(r->status == 401, path);
    CHECK(json::parse(r->body)["error"] == "wymagane logowanie");
  }
  CHECK(f.client->Put("/api/config", "{}", "application/json")->status == 401);
  CHECK(f.client->Post("/api/stations", "{}", "application/json")->status == 401);
  CHECK(f.client->Delete("/api/stations/s1")->status == 401);
  CHECK(f.client->Put("/api/stations/s1", "{}", "application/json")->status == 401);
  CHECK(f.client->Post("/api/password", R"({"current":"a","password":"bbbbbbbb"})", "application/json")->status == 401);
  CHECK(f.client->Post("/api/logout", "", "application/json")->status == 401);
  CHECK(f.client->Get("/api/live")->status == 401);
  CHECK(f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json")->status == 409);  // no password yet

  // first password: at least 8 characters, only once
  CHECK(f.client->Post("/api/setup", R"({"password":"krotkie"})", "application/json")->status == 400);
  auto setup = f.client->Post("/api/setup", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(setup);
  CHECK(setup->status == 200);
  const std::string cookie = setup->get_header_value("Set-Cookie");
  CHECK(cookie.find("HttpOnly") != std::string::npos);
  CHECK(cookie.find("SameSite=Strict") != std::string::npos);
  // not the BounceAES Master cookie: both panels run on one computer (cookies ignore the port)
  CHECK(cookie.rfind("bounce_encoder_session=", 0) == 0);
  CHECK(f.client->Post("/api/setup", R"({"password":"innehaslo22"})", "application/json")->status == 409);
  f.take_cookie(setup);
  CHECK(f.get("/api/auth-state")["logged_in"] == true);
  f.get("/api/config");

  // the hash is in the file and nowhere in the API
  CHECK(bam::verify_password(kPassword, f.file()["password_hash"].get<std::string>()));
  CHECK_FALSE(f.get("/api/config").contains("password_hash"));

  // logout ends the session
  CHECK(f.client->Post("/api/logout", f.auth, "", "application/json")->status == 200);
  CHECK(f.client->Get("/api/config", f.auth)->status == 401);
  CHECK(f.client->Get("/api/config", httplib::Headers{{"Cookie", "bounce_encoder_session=zmyslony"}})->status == 401);

  // login
  auto bad = f.client->Post("/api/login", R"({"password":"zlehaslo123"})", "application/json");
  CHECK(bad->status == 401);
  CHECK(json::parse(bad->body)["error"] == "nieprawidłowe hasło");
  auto good = f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(good->status == 200);
  f.take_cookie(good);
  f.get("/api/status");

  // password change needs the current one
  CHECK(f.post("/api/password", {{"current", "zlehaslo123"}, {"password", "nowehaslo99"}})->status == 403);
  CHECK(f.post("/api/password", {{"current", kPassword}, {"password", "nowe"}})->status == 400);
  CHECK(f.post("/api/password", {{"current", kPassword}, {"password", "nowehaslo99"}})->status == 200);
  CHECK(f.client->Post("/api/login", json{{"password", "nowehaslo99"}}.dump(), "application/json")->status == 200);
  CHECK(bam::verify_password("nowehaslo99", f.file()["password_hash"].get<std::string>()));

  // the embedded panel is public
  auto index = f.client->Get("/");
  REQUIRE(index);
  CHECK(index->status == 200);
  CHECK(index->get_header_value("Content-Type").find("text/html") == 0);
  CHECK(index->body.find("Bounce Encoder") != std::string::npos);
  CHECK(f.client->Get("/brak.js")->status == 404);
}

// The panel (task 9) is a set of embedded files: each is served with its type and the panel CSP,
// everything index.html loads is embedded, and nothing in it runs inline (the CSP forbids that).
TEST_CASE("encoder HTTP: the embedded panel files") {
  Fixture f;
  auto expected_type = [](const std::string& path) -> std::string {
    const std::string ext = path.substr(path.rfind('.'));
    if (ext == ".html") return "text/html; charset=utf-8";
    if (ext == ".js") return "text/javascript; charset=utf-8";
    if (ext == ".css") return "text/css; charset=utf-8";
    if (ext == ".svg") return "image/svg+xml";
    if (ext == ".png") return "image/png";
    return "";
  };
  std::set<std::string> embedded;
  for (size_t i = 0; i < be::kEncoderPanelAssetCount; ++i) {
    const be::EncoderPanelAsset& a = be::kEncoderPanelAssets[i];
    CAPTURE(a.path);
    embedded.insert(a.path);
    CHECK(std::string(a.mime) == expected_type(a.path));  // no file of an unknown type in encoder/panel/
    auto r = f.client->Get(a.path);
    REQUIRE(r);
    CHECK(r->status == 200);
    CHECK(r->get_header_value("Content-Type") == a.mime);
    CHECK(r->get_header_value("X-Content-Type-Options") == "nosniff");
    CHECK(r->get_header_value("Content-Security-Policy").find("default-src 'self'") == 0);
    CHECK(r->body.size() == a.size);
    CHECK(std::memcmp(r->body.data(), a.data, a.size) == 0);
  }
  for (const char* need : {"/index.html", "/app.js", "/logic.js", "/meters.js", "/style.css", "/logo.svg", "/favicon.png", "/apple-touch-icon.png"})
    CHECK_MESSAGE(embedded.count(need) == 1, need);

  // the logo the login screen and the top bar show
  CHECK(json::parse(f.client->Get("/api/auth-state")->body)["logo"] == "logo.svg");

  // every file index.html refers to is embedded; scripts only from files, the helpers first
  auto index = f.client->Get("/");
  REQUIRE(index);
  const std::string html = index->body;
  CHECK(html.find("<title>Bounce Encoder</title>") != std::string::npos);
  CHECK(html.find("Encoder</span>") != std::string::npos);  // the brand caption
  const std::regex ref(R"re((?:src|href)="([^"#:]+)")re");
  int refs = 0;
  for (auto it = std::sregex_iterator(html.begin(), html.end(), ref); it != std::sregex_iterator(); ++it, ++refs)
    CHECK_MESSAGE(embedded.count("/" + (*it)[1].str()) == 1, (*it)[1].str());
  CHECK(refs >= 5);
  const std::regex script(R"(<script\b([^>]*)>)");
  std::vector<std::string> scripts;
  for (auto it = std::sregex_iterator(html.begin(), html.end(), script); it != std::sregex_iterator(); ++it) scripts.push_back((*it)[1].str());
  REQUIRE(scripts.size() == 3);
  CHECK(scripts[0] == R"( src="logic.js")");
  CHECK(scripts[1] == R"( src="meters.js")");  // the meter wall, before app.js uses it
  CHECK(scripts[2] == R"( src="app.js")");
  CHECK_FALSE(std::regex_search(html, std::regex(R"(\son[a-z]+\s*=)")));  // no inline event handlers
  CHECK(html.find("javascript:") == std::string::npos);
}

TEST_CASE("encoder HTTP: config get and put, passwords never leave the server") {
  Fixture f;
  f.setup_and_login();

  json cfg = f.get("/api/config");
  CHECK(cfg["version"] == 1);
  CHECK(cfg["stations"].empty());
  CHECK_FALSE(cfg.contains("password_hash"));

  // a station with a stream password; the station stays disabled (nothing to receive here)
  cfg["stations"] = json::array({station_json("Radio Test", false, "zrodlo123")});
  auto r = f.put("/api/config", cfg);
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json out = json::parse(r->body);
  CHECK(out["ok"] == true);
  const json& st = out["config"]["stations"][0];
  CHECK(st["id"] == "s1");
  CHECK(st["inputs"][0]["name"] == "Wejscie");  // normalize_config named it after the SDP
  CHECK(st["streams"][0]["password"] == "");
  CHECK(st["streams"][0]["password_set"] == true);
  CHECK(r->body.find("zrodlo123") == std::string::npos);
  CHECK(f.get("/api/config").dump().find("zrodlo123") == std::string::npos);
  CHECK(f.get("/api/config")["stations"][0]["streams"][0]["password_set"] == true);
  // saved to the file, with the password
  CHECK(f.file()["stations"][0]["streams"][0]["password"] == "zrodlo123");
  CHECK(f.engine.config().stations.at(0).streams.at(0).password == "zrodlo123");

  // the config as the panel got it (password "") goes back unchanged: the password is kept
  cfg = f.get("/api/config");
  cfg["stations"][0]["name"] = "Radio Nowe";
  r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["stations"][0]["name"] == "Radio Nowe");
  CHECK(f.file()["stations"][0]["streams"][0]["password"] == "zrodlo123");

  // ruling E7: another server without a new password is refused, and the message says why
  json moved = f.get("/api/config");
  moved["stations"][0]["streams"][0]["host"] = "localhost";
  r = f.put("/api/config", moved);
  REQUIRE(r);
  CHECK(r->status == 400);
  out = json::parse(r->body);
  CHECK(out["ok"] == false);
  REQUIRE(!out["issues"].empty());
  CHECK(out["issues"][0]["field"] == "stations[0].streams[0].password");
  CHECK(out["issues"][0]["message"].get<std::string>().find("hasło") != std::string::npos);
  CHECK(out["issues"][0]["message"].get<std::string>().find("po zmianie serwera") != std::string::npos);
  CHECK(out["error"] == out["issues"][0]["message"]);
  CHECK(f.file()["stations"][0]["streams"][0]["host"] == kLoopback);  // nothing changed
  CHECK(f.engine.config().stations.at(0).streams.at(0).host == kLoopback);

  // an invalid combination: 400 with the Polish issue, nothing changes
  json bad = f.get("/api/config");
  bad["stations"][0]["streams"][0]["bitrate_kbps"] = 999;
  r = f.put("/api/config", bad);
  CHECK(r->status == 400);
  out = json::parse(r->body);
  CHECK(out["issues"][0]["field"] == "stations[0].streams[0]");  // the encoder settings as a whole
  CHECK(out["issues"][0]["message"].get<std::string>().find("bitrate") != std::string::npos);
  CHECK(f.file()["stations"][0]["streams"][0]["bitrate_kbps"] == 128);

  // a body that is not a configuration
  r = f.client->Put("/api/config", f.auth, "{nie json", "application/json");
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["error"] == "nieprawidłowy JSON w treści żądania");
  r = f.put("/api/config", json::array());
  CHECK(r->status == 400);
  r = f.put("/api/config", {{"stations", "nie lista"}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["error"].get<std::string>().find("stations") != std::string::npos);
  r = f.put("/api/config", {{"version", 2}});
  CHECK(r->status == 400);

  // top-level keys that are left out keep their value; a password_hash in the body is ignored
  r = f.put("/api/config", {{"ptp_domain", 5}, {"password_hash", "podrobiony"}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["ptp_domain"] == 5);
  CHECK(f.file()["stations"].size() == 1);
  CHECK(f.file()["stations"][0]["streams"][0]["password"] == "zrodlo123");
  CHECK(bam::verify_password(kPassword, f.file()["password_hash"].get<std::string>()));

  // a panel address change takes effect after a restart: said in the notices
  r = f.put("/api/config", {{"http_port", 8071}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["notices"].dump().find("ponownym uruchomieniu") != std::string::npos);
  CHECK(f.file()["http_port"] == 8071);

  // a body over 1 MB is refused on its headers and never read: the server answers 413 at once, so a
  // client still sending may see the connection reset instead of the answer
  const std::string huge(be::kMaxApiBodyBytes + 1, ' ');
  r = f.client->Put("/api/config", f.auth, huge, "application/json");
  if (r) {
    CHECK(r->status == 413);
    CHECK(json::parse(r->body)["error"].get<std::string>().find("za duża") != std::string::npos);
  }
  CHECK(raw_status(f.server->port(), "PUT /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nCookie: " +
                                         f.cookie() + "\r\nContent-Length: " + std::to_string(be::kMaxApiBodyBytes + 1) + "\r\n\r\n") == 413);
  CHECK(f.file()["http_port"] == 8071);
  f.get("/api/config");  // still answering
}

TEST_CASE("encoder HTTP: stations are added, edited and deleted") {
  Fixture f;
  f.setup_and_login();

  auto r = f.post("/api/stations", station_json("Pierwsza", false, "haslo-a", "/a.mp3"));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json out = json::parse(r->body);
  CHECK(out["ok"] == true);
  CHECK(out["id"] == "s1");
  CHECK(out["config"]["stations"].size() == 1);

  // an id in the body is not taken over: a new station always gets a free one
  json second = station_json("Druga", false, "haslo-b", "/b.mp3");
  second["id"] = "s1";
  r = f.post("/api/stations", second);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["id"] == "s2");
  CHECK(f.file()["stations"].size() == 2);
  CHECK(json::parse(r->body).dump().find("haslo-b") == std::string::npos);

  // a new station without a stream password is refused (an enabled stream needs one)
  r = f.post("/api/stations", station_json("Trzecia", false, "", "/c.mp3"));
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["issues"][0]["field"] == "stations[2].streams[0].password");
  CHECK(f.file()["stations"].size() == 2);
  CHECK(f.post("/api/stations", json::array())->status == 400);

  // editing one station: its passwords are kept, the id from the path wins
  json edit = f.get("/api/config")["stations"][1];
  edit["name"] = "Druga po zmianie";
  edit["id"] = "inne";
  r = f.put("/api/stations/s2", edit);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["stations"][1]["id"] == "s2");
  CHECK(f.file()["stations"][1]["name"] == "Druga po zmianie");
  CHECK(f.file()["stations"][1]["streams"][0]["password"] == "haslo-b");
  CHECK(f.put("/api/stations/s9", edit)->status == 404);

  // deleting the first station keeps the second one's id and password
  r = f.client->Delete("/api/stations/s1", f.auth);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json file = f.file();
  REQUIRE(file["stations"].size() == 1);
  CHECK(file["stations"][0]["id"] == "s2");
  CHECK(file["stations"][0]["streams"][0]["password"] == "haslo-b");
  CHECK(f.engine.config().stations.size() == 1);
  CHECK(f.client->Delete("/api/stations/s1", f.auth)->status == 404);

  // one update deletes a station and adds one: the new one never gets the deleted one's id (ruling S4)
  json whole = f.get("/api/config");
  REQUIRE(whole["stations"].size() == 1);
  whole["stations"] = json::array({station_json("Zastepcza", false, "haslo-z", "/z.mp3")});
  r = f.put("/api/config", whole);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["config"]["stations"][0]["id"] == "s3");
  CHECK_FALSE(json::parse(r->body)["config"].contains("next_station_number"));  // bookkeeping of the file only
  CHECK(f.file()["next_station_number"] == 4);
  r = f.client->Delete("/api/stations/s3", f.auth);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  r = f.post("/api/stations", station_json("Kolejna", false, "haslo-k", "/k.mp3"));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["id"] == "s4");

  // the 16-station limit
  for (int i = 0; i < 15; ++i) {
    r = f.post("/api/stations", {{"name", "Stacja " + std::to_string(i)}, {"enabled", false}});
    REQUIRE_MESSAGE(r->status == 200, r->body);
  }
  r = f.post("/api/stations", {{"name", "Za dużo"}, {"enabled", false}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["error"].get<std::string>().find("16") != std::string::npos);
  CHECK(f.file()["stations"].size() == 16);
}

TEST_CASE("encoder HTTP: codecs endpoint (availability, allowed settings, bitrate hints)") {
  Fixture f;
  f.setup_and_login();
  const json c = f.get("/api/codecs");

  CHECK(c["rates"] == json({48000, 44100, 32000, 24000, 22050}));
  REQUIRE(c["codecs"].size() == 5);
  auto codec = [&](const std::string& id) -> json {
    for (const auto& x : c["codecs"])
      if (x["id"] == id) return x;
    FAIL("no codec " << id);
    return {};
  };
  auto rate = [&](const json& codec_json, uint32_t hz) -> json {
    for (const auto& x : codec_json["rates"])
      if (x["sample_rate"] == hz) return x;
    return nullptr;
  };

  for (be::Codec k : be::kCodecs) {
    const json x = codec(be::codec_name(k));
    CHECK(x["available"] == be::codec_available(k));
    CHECK(x["content_type"] == be::codec_content_type(k));
    if (x["available"] == true) {
      CHECK(x["reason"] == "");
    } else {
      CHECK(x["reason"].get<std::string>().find("niedostępny") != std::string::npos);
    }
  }

  const json mp3 = codec("mp3");
  CHECK(mp3["label"] == "MP3");
  CHECK(mp3["lossless"] == false);
  CHECK(mp3["min_kbps"] == 32);
  CHECK(mp3["max_kbps"] == 320);
  // MPEG-1 steps at 44.1 kHz, MPEG-2 steps (at most 160) at 22.05 / 24 kHz
  const json mp3_44 = rate(mp3, 44100);
  CHECK(mp3_44["min_kbps"] == 32);
  CHECK(mp3_44["max_kbps"] == 320);
  CHECK(mp3_44["steps"] == json({32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}));
  const json mp3_22 = rate(mp3, 22050);
  CHECK(mp3_22["max_kbps"] == 160);
  CHECK(mp3_22["steps"].back() == 160);
  for (const auto& s : mp3_22["steps"]) {
    std::string err;
    CHECK(be::validate_encoder_settings({be::Codec::Mp3, s.get<uint32_t>(), 22050, 2}, &err));
  }

  // AAC-LC: any value in the range, at most 12 bits per sample period
  const json aac = codec("aac");
  CHECK(aac["label"] == "AAC-LC");
  CHECK(rate(aac, 48000)["max_kbps"] == 320);
  CHECK(rate(aac, 48000)["steps"].is_null());
  CHECK(rate(aac, 24000)["max_kbps"] == 288);
  CHECK(rate(aac, 22050)["max_kbps"] == 264);

  // HE-AAC v1 / v2: three rates only
  const json he = codec("he-aac");
  CHECK(he["rates"].size() == 3);
  CHECK(rate(he, 24000).is_null());
  CHECK(rate(he, 32000)["min_kbps"] == 24);
  CHECK(rate(he, 32000)["max_kbps"] == 128);
  const json he2 = codec("he-aac-v2");
  CHECK(rate(he2, 48000)["min_kbps"] == 16);
  CHECK(rate(he2, 48000)["max_kbps"] == 64);

  const json flac = codec("flac");
  CHECK(flac["lossless"] == true);
  CHECK(flac["available"] == true);
  CHECK(flac["rates"].size() == 5);

  // spec §8: the MP3 equivalents and the codec recommendation
  const json& eq = c["mp3_equivalents"];
  REQUIRE(eq.size() == 5);
  CHECK(eq[0]["codec"] == "he-aac-v2");
  CHECK(eq[0]["min_kbps"] == 32);
  CHECK(eq[0]["mp3"] == "~96 kb/s");
  CHECK(eq[4]["codec"] == "aac");
  CHECK(eq[4]["min_kbps"] == 192);
  CHECK(eq[4]["max_kbps"].is_null());
  CHECK(eq[4]["mp3"] == "~256–320 kb/s");
  const json& rec = c["recommendations"];
  REQUIRE(rec.size() == 3);
  CHECK(rec[0]["codec"] == "he-aac-v2");
  CHECK(rec[0]["max_kbps"] == 48);
  CHECK(rec[2]["codec"] == "aac");
  CHECK(rec[2]["min_kbps"] == 96);
  CHECK(c["recommendation_text"] == "HE-AACv2 do 48 kb/s, HE-AAC 48–96 kb/s, AAC-LC powyżej 96 kb/s");
}

TEST_CASE("encoder HTTP: status of stations, inputs, streams and PTP") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", station_json("Radio Status", true, "zrodlo123"));
  REQUIRE_MESSAGE(r->status == 200, r->body);

  json s;
  // nothing listens on 127.0.0.1:1: the stream reports the Icecast error
  REQUIRE(wait_for(
      [&] {
        s = f.get("/api/status");
        return s["stations"].size() == 1 && s["stations"][0]["streams"].size() == 1 &&
               s["stations"][0]["streams"][0]["state"] == "error";
      },
      10000));
  CHECK(s["running"] == true);
  CHECK(s["version"] == "1.7.0");
  CHECK(s["ptp"]["enabled"] == false);
  CHECK(s["ptp"]["state"] == "disabled");
  CHECK(s["ptp"]["free_run"] == true);
  const json& st = s["stations"][0];
  CHECK(st["id"] == "s1");
  CHECK(st["name"] == "Radio Status");
  CHECK(st["running"] == true);
  CHECK(st["peak_db"].size() == 2);
  const json& in = st["inputs"][0];
  CHECK(in["address"] == "239.69.230.1:15230");
  CHECK(in["signal"] == false);
  CHECK(in["rx"].contains("packets"));
  CHECK(in["peak_db"].size() == 2);
  const json& str = st["streams"][0];
  CHECK(str["id"] == "str1");
  CHECK(str["codec"] == "mp3");
  CHECK(str["mount"] == "/radio.mp3");
  CHECK(str["error"] == "serwer nieosiągalny");
  CHECK(str.contains("bytes_sent"));
  CHECK(str.contains("kbps"));
  CHECK(str.contains("reconnects"));
  CHECK(str.contains("dropped_bytes"));
  CHECK(str.contains("queue_dropped_frames"));
  CHECK(str["connected_s"] == 0);  // never connected (the panel's "Połączony" column)
  CHECK(str["encoder_failed"] == !be::codec_available(be::Codec::Mp3));
  if (be::codec_available(be::Codec::Mp3)) {
    CHECK(str["codec_library"] == be::codec_library_path(be::Codec::Mp3));
  } else {
    CHECK(str["codec_library"] == "niedostępny");
  }
  CHECK(s.dump().find("zrodlo123") == std::string::npos);

  // the public health summary the tray polls
  const json h = json::parse(f.client->Get("/api/health")->body);
  CHECK(h["streams_enabled"] == 1);
  CHECK(h["streams_streaming"] == 0);
  CHECK(h["ptp"] == "disabled");

  // the live feed: the status document as server-sent events
  std::string live;
  f.client->Get("/api/live", f.auth, [&](const char* data, size_t len) {
    live.append(data, len);
    return live.find("\n\n") == std::string::npos;  // one event is enough
  });
  REQUIRE(live.rfind("event: status\ndata: ", 0) == 0);
  const json ev = json::parse(live.substr(20, live.find("\n\n") - 20));
  CHECK(ev["stations"][0]["id"] == "s1");
  CHECK(live.find("zrodlo123") == std::string::npos);
  CHECK(f.client->Get("/api/live")->status == 401);

  // logs and network interfaces for the panel
  CHECK(f.get("/api/logs").is_array());
  CHECK(f.get("/api/interfaces").is_array());
}

TEST_CASE("encoder service: startup configuration") {
  SUBCASE("no file: the defaults are written") {
    const std::string path = unique_path("start");
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(c.http_port == 8070);
    CHECK(c.http_bind_icecast);  // the product default (1.7): the panel on the Icecast card, 127.0.0.1 while it is automatic
    CHECK(c.http_bind == "127.0.0.1");
    CHECK(exists(path));
    std::remove(path.c_str());
  }
  SUBCASE("unreadable file: kept as .bad, the defaults used") {
    const std::string path = unique_path("start");
    std::ofstream(path) << "{ to nie jest konfiguracja";
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(c.stations.empty());
    CHECK(read_file(path + ".bad") == "{ to nie jest konfiguracja");
    CHECK(be::config_from_json(read_file(path), nullptr));
    std::remove(path.c_str());
    std::remove((path + ".bad").c_str());
  }
  SUBCASE("errors: the bad station is disabled, a bad global setting goes back to its default") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["http_port"] = 70000;
    j["stations"] = json::array({station_json("Dobra", true, "haslo1", "/a.mp3"), station_json("Zla", true, "haslo2", "/b.mp3")});
    j["stations"][1]["streams"][0]["bitrate_kbps"] = 999;
    j["stations"][1]["enabled"] = true;
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    CHECK(c.http_port == 8070);
    REQUIRE(c.stations.size() == 2);
    CHECK(c.stations[0].enabled);
    CHECK_FALSE(c.stations[1].enabled);
    CHECK_FALSE(c.stations[1].streams[0].enabled);
    CHECK(c.stations[1].streams[0].bitrate_kbps == 999);  // kept for the user to fix
    CHECK(c.stations[1].inputs[0].enabled);
    CHECK(json::parse(read_file(path))["http_port"] == 70000);  // the file is not rewritten
    std::remove(path.c_str());
  }
  SUBCASE("an unknown ptp_role in the file is read as slave with a warning; the rest of the file is kept") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["ptp_role"] = "master";  // a hand edit
    j["ptp_priority1"] = 90;
    j["http_port"] = 8123;
    j["stations"] = json::array({station_json("Dobra", true, "haslo1", "/a.mp3")});
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(c.ptp_role == bam::PtpRole::Slave);
    CHECK(c.ptp_priority1 == 90);
    CHECK(c.http_port == 8123);
    CHECK(c.stations.size() == 1);
    CHECK(read_file(path + ".bad").empty());  // not treated as a corrupt file
    bool warned = false;
    for (const bam::LogEntry& e : bam::Logger::instance().recent(500))
      warned |= e.level == bam::LogLevel::Warning && e.message.find("ptp_role") != std::string::npos;
    CHECK(warned);
    std::remove(path.c_str());
  }
  SUBCASE("an invalid panel address fails closed: 127.0.0.1, not every interface") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["http_bind"] = "127.0.0.l";  // a typo for a local-only address
    j["http_bind_icecast"] = false;  // with the flag on, the typo is replaced by the card's address before validation
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    CHECK(c.http_bind == "127.0.0.1");
    CHECK_FALSE(c.http_bind_icecast);
    std::remove(path.c_str());
  }
  SUBCASE("an invalid Icecast card with the panel on it listens on 127.0.0.1 only") {
    be::EncoderConfig c = be::default_encoder_config();
    c.http_bind_icecast = true;
    c.icecast_interface_ip = "10.1.2.l";
    CHECK(be::panel_listen_addresses(c) == std::vector<std::string>{"127.0.0.1"});
  }
  SUBCASE("a file no repair can save: the defaults, with the panel on this computer only") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["meter_reference_dbfs"] = -100;  // out of range, and no per-field repair exists for it
    j["http_bind_icecast"] = true;
    j["icecast_interface_ip"] = "192.0.2.1";
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    CHECK(exists(path + ".bad"));
    CHECK_FALSE(c.http_bind_icecast);  // fail closed: not the product default of following the card
    CHECK(c.http_bind == "127.0.0.1");
    CHECK(be::panel_listen_addresses(c) == std::vector<std::string>{"127.0.0.1"});
    std::remove(path.c_str());
    std::remove((path + ".bad").c_str());
  }
  SUBCASE("a station still invalid while disabled is left out, the file kept as .bad") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["stations"] = json::array({station_json("Dobra", true, "haslo1", "/a.mp3"), station_json("Zla", true, "haslo2", "/b.mp3")});
    j["stations"][1]["inputs"][0]["gain_db"] = 40;  // a range error: checked on disabled stations too
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    REQUIRE(c.stations.size() == 1);
    CHECK(c.stations[0].name == "Dobra");
    CHECK(exists(path + ".bad"));
    CHECK(json::parse(read_file(path))["stations"].size() == 2);
    std::remove(path.c_str());
    std::remove((path + ".bad").c_str());
  }
  SUBCASE("a bad processing block: the station runs without processing, the bad value is dropped, no key logged") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["stereotool_default_key"] = "SEKRETD-bez-nawiasow";  // a bad global key: dropped (as a default)
    j["stereotool_web_port_base"] = 8065;                  // 8065–8080 holds the panel port 8070
    j["stations"] = json::array({station_json("Jeden", true, "haslo1", "/a.mp3"), station_json("Dwa", true, "haslo2", "/b.mp3"),
                                 station_json("Trzy", true, "haslo3", "/c.mp3")});
    j["stations"][0]["processing"] = {{"enabled", true}, {"license_key", "SEKRETA-bez-nawiasow"}, {"preset", "../zly.sts"}};
    j["stations"][1]["processing"] = {{"enabled", true}, {"license_key", "<SEKRETB-dobry>"}, {"preset", ""}};
    j["stations"][2]["processing"] = {{"enabled", true}, {"license_key", ""}, {"preset", "FM.sts"}};  // needed the default key
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    CHECK(c.stereotool_default_key.empty());
    CHECK(c.stereotool_web_port_base == 8100);
    REQUIRE(c.stations.size() == 3);
    for (const auto& st : c.stations) {
      CHECK_MESSAGE(st.enabled, st.name);  // never silence because of processing
      CHECK_FALSE(st.processing.enabled);
      CHECK(st.streams[0].enabled);
    }
    CHECK(c.stations[0].processing.license_key.empty());
    CHECK(c.stations[0].processing.preset.empty());
    CHECK(c.stations[1].processing.license_key == "<SEKRETB-dobry>");  // valid: kept
    CHECK(c.stations[2].processing.preset == "FM.sts");
    // a dropped key is not lost: the file is kept as .bad (admin-only folder, like config.json)
    REQUIRE(exists(path + ".bad"));
    CHECK(read_file(path + ".bad") == read_file(path));
    CHECK(read_file(path + ".bad").find("SEKRETA-bez-nawiasow") != std::string::npos);
    bool told = false, told_station_key = false, told_default_key = false;
    for (const auto& e : bam::Logger::instance().recent()) {
      CHECK_MESSAGE(e.message.find("SEKRET") == std::string::npos, e.message);
      told |= e.message.find("„Trzy”") != std::string::npos && e.message.find("processing") != std::string::npos;
      told_station_key |= e.message.find("Klucz licencji Stereo Tool stacji „Jeden” usunięty z konfiguracji (kopia pliku: " +
                                         path + ".bad)") != std::string::npos;
      told_default_key |=
          e.message.find("Domyślny klucz Stereo Tool usunięty z konfiguracji (kopia pliku: " + path + ".bad)") != std::string::npos;
    }
    CHECK(told);
    CHECK(told_station_key);
    CHECK(told_default_key);
    std::remove(path.c_str());
    std::remove((path + ".bad").c_str());
  }
  SUBCASE("only a bad preset name: processing off, no copy of the file") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["stations"] = json::array({station_json("Preset", true, "haslo1", "/a.mp3")});
    j["stations"][0]["processing"] = {{"enabled", true}, {"license_key", "<SEKRETC-dobry>"}, {"preset", "zly/preset.sts"}};
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    REQUIRE(c.stations.size() == 1);
    CHECK(c.stations[0].enabled);
    CHECK_FALSE(c.stations[0].processing.enabled);
    CHECK(c.stations[0].processing.preset.empty());
    CHECK(c.stations[0].processing.license_key == "<SEKRETC-dobry>");
    CHECK_FALSE(exists(path + ".bad"));
    std::remove(path.c_str());
  }
  SUBCASE("two stations on one Stereo Tool key: one warning logged, naming both, without the key") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["stations"] = json::array({station_json("Klucz Pierwsza", true, "haslo1", "/a.mp3"),
                                 station_json("Klucz Druga", true, "haslo2", "/b.mp3")});
    for (auto& st : j["stations"]) st["processing"] = {{"enabled", true}, {"license_key", "<SEKRETW-wspolny>"}, {"preset", "FM.sts"}};
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    REQUIRE(c.stations.size() == 2);
    CHECK(c.stations[0].processing.enabled);  // a warning only: both keep processing
    CHECK(c.stations[1].processing.enabled);
    int warnings = 0;
    for (const auto& e : bam::Logger::instance().recent()) {
      CHECK_MESSAGE(e.message.find("SEKRET") == std::string::npos, e.message);
      if (e.message.find("„Klucz Druga”") != std::string::npos && e.message.find("„Klucz Pierwsza”") != std::string::npos &&
          e.message.find("ten sam klucz licencji Stereo Tool") != std::string::npos) {
        ++warnings;
        CHECK(e.level == bam::LogLevel::Warning);
      }
    }
    CHECK(warnings == 1);
    CHECK_FALSE(exists(path + ".bad"));
    std::remove(path.c_str());
  }
  SUBCASE("a bad web port base next to a panel on 8100: a base that does not hold the panel port") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["http_port"] = 8105;
    j["stereotool_web_port_base"] = 80;
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    CHECK(c.http_port == 8105);
    CHECK(c.stereotool_web_port_base == 8200);
    std::remove(path.c_str());
  }
  SUBCASE("duplicate or out-of-range web port slots: a free one, processing stays on, the others keep theirs") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j["stations"] = json::array({station_json("Pierwsza", true, "haslo1", "/a.mp3"), station_json("Druga", true, "haslo2", "/b.mp3"),
                                 station_json("Trzecia", true, "haslo3", "/c.mp3")});
    j["stations"][0]["processing"] = {{"enabled", true}, {"preset", "FM.sts"}, {"license_key", "<SLOT-TEST-KEY>"}, {"web_port_slot", 5}};
    j["stations"][1]["processing"] = {{"enabled", true}, {"preset", "FM.sts"}, {"license_key", "<SLOT-TEST-KEY2>"}, {"web_port_slot", 5}};
    j["stations"][2]["processing"] = {{"web_port_slot", 40}};
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    REQUIRE(c.stations.size() == 3);
    CHECK(c.stations[0].processing.web_port_slot == 5);  // the first holder keeps it
    CHECK(c.stations[1].processing.web_port_slot == 0);  // the lowest free ones
    CHECK(c.stations[2].processing.web_port_slot == 1);
    CHECK(c.stations[1].processing.enabled);  // never a reason to switch processing off
    CHECK(c.stations[1].enabled);
    CHECK_FALSE(exists(path + ".bad"));
    bool logged = false;
    for (const auto& e : bam::Logger::instance().recent())
      logged = logged || e.message.find("Stacja „Druga”: nowy port interfejsu WWW Stereo Tool 8100") != std::string::npos;
    CHECK(logged);
    std::remove(path.c_str());
  }
  SUBCASE("ids that differ only in case (a 1.0 file): the later station gets a new id, nothing is disabled") {
    const std::string path = unique_path("start");
    json j = json::parse(be::config_to_json(be::default_encoder_config()));
    j.erase("next_station_number");  // as Bounce Encoder 1.0 wrote it
    j["stations"] = json::array({station_json("Mala", true, "haslo1", "/a.mp3"), station_json("Wielka", true, "haslo2", "/b.mp3"),
                                 station_json("Trzecia", true, "haslo3", "/c.mp3")});
    j["stations"][0]["id"] = "s1";
    j["stations"][1]["id"] = "S1";
    j["stations"][2]["id"] = "s2";
    std::ofstream(path) << j.dump();
    const be::EncoderConfig c = be::load_startup_config(path);
    CHECK(be::validate_config(c).empty());
    REQUIRE(c.stations.size() == 3);
    CHECK(c.stations[0].id == "s1");
    CHECK(c.stations[1].id == "s3");  // a number never given in this file
    CHECK(c.stations[2].id == "s2");
    for (const auto& st : c.stations) CHECK_MESSAGE(st.enabled, st.name);
    CHECK(c.stations[1].streams[0].password == "haslo2");  // the station as it was, under its new id
    CHECK_FALSE(exists(path + ".bad"));
    bool logged = false;
    for (const auto& e : bam::Logger::instance().recent())
      logged = logged || e.message.find("Stacja „Wielka”: identyfikator „S1” różni się od „s1” tylko wielkością liter; nowy identyfikator „s3”") !=
                             std::string::npos;
    CHECK(logged);
    std::remove(path.c_str());
  }
}

TEST_CASE("encoder HTTP: bodies without a length, chunked or too large are refused before they are read") {
  Fixture f;
  const uint16_t port = f.server->port();

  // public endpoint, chunked: refused, the handler never ran
  CHECK(status_or_reset(raw_status(port, chunked_request("POST", "/api/setup", json{{"password", kPassword}}.dump())), 411));
  CHECK(json::parse(f.client->Get("/api/auth-state")->body)["password_set"] == false);
  // no Content-Length at all (the body would run until the connection closes)
  CHECK(status_or_reset(raw_status(port, "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n\r\n"
                                         "{\"password\":\"zlehaslo123\"}"),
                        411));
  // a 3 MB chunk announced: refused on the headers
  CHECK(status_or_reset(raw_status(port, "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                         "Transfer-Encoding: chunked\r\n\r\n300000\r\n" + std::string(65536, 'a')),
                        411));

  // with a session the same
  f.setup_and_login();
  CHECK(status_or_reset(raw_status(port, chunked_request("PUT", "/api/config", R"({"ptp_domain":7})", f.cookie())), 411));
  CHECK(f.file()["ptp_domain"] == 0);
  // a Content-Length over 1 MB: 413 at once, without waiting for (or skipping) the body
  CHECK(raw_status(port, "PUT /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nCookie: " +
                             f.cookie() + "\r\nContent-Length: 2000000000\r\n\r\n", 2000) == 413);
  // the server still answers normally
  f.get("/api/config");
}

TEST_CASE("encoder HTTP: a body must be JSON (no cross-origin simple requests)") {
  Fixture f;
  // a form or text/plain POST is what another web page can send without CORS: refused
  auto r = f.client->Post("/api/setup", json{{"password", kPassword}}.dump(), "text/plain");
  REQUIRE(r);
  CHECK(r->status == 415);
  CHECK(json::parse(r->body)["error"].get<std::string>().find("application/json") != std::string::npos);
  CHECK(f.client->Post("/api/setup", "password=tajnehaslo1", "application/x-www-form-urlencoded")->status == 415);
  CHECK(json::parse(f.client->Get("/api/auth-state")->body)["password_set"] == false);
  CHECK(f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "text/plain")->status == 415);
  // a bounded body is read before the answer, so the client always gets the whole answer (with
  // bytes left unread at the close, Windows would reset the connection and lose it)
  auto big = f.client->Post("/api/setup", std::string(200000, 'x'), "text/plain");
  REQUIRE(big);
  CHECK(big->status == 415);
  CHECK(json::parse(big->body)["error"].get<std::string>().find("application/json") != std::string::npos);

  f.setup_and_login();
  CHECK(f.client->Put("/api/config", f.auth, R"({"ptp_domain":3})", "text/plain")->status == 415);
  CHECK(f.file()["ptp_domain"] == 0);
  CHECK(f.client->Put("/api/config", f.auth, R"({"ptp_domain":3})", "application/json; charset=utf-8")->status == 200);
  // a POST without a body needs no type
  CHECK(f.client->Post("/api/logout", f.auth)->status == 200);
}

TEST_CASE("encoder HTTP: the first password only through a loopback Host (no DNS rebinding)") {
  // A web page in a browser on the encoder computer can rebind its own domain to 127.0.0.1: its
  // requests then come from 127.0.0.1 and are same-origin, but carry the page's Host.
  const std::string body = json{{"password", kPassword}}.dump();
  {
    Fixture f;
    for (const char* host : {"evil.example", "evil.example:8070", "127.0.0.1.evil.example", "localhost.evil.example",
                             "192.168.1.10:8070", "[::2]:8070", ""}) {
      auto r = f.client->Post("/api/setup", {{"Host", host}}, body, "application/json");
      REQUIRE(r);
      CHECK_MESSAGE(r->status == 403, host);
      CHECK(json::parse(r->body)["error"].get<std::string>().find("127.0.0.1") != std::string::npos);
      // the panel shows the "open http://127.0.0.1:port" hint instead of the form
      CHECK(json::parse(f.client->Get("/api/auth-state", {{"Host", host}})->body)["local"] == false);
    }
    // HTTP/1.0 without any Host
    CHECK(raw_status(f.server->port(), "POST /api/setup HTTP/1.0\r\nContent-Type: application/json\r\nContent-Length: " +
                                           std::to_string(body.size()) + "\r\n\r\n" + body) == 403);
    CHECK(json::parse(f.client->Get("/api/auth-state")->body)["password_set"] == false);
    const json saved = f.file();
    CHECK(saved.value("password_hash", std::string()).empty());
  }
  const auto port_of = [](const Fixture& f) { return std::to_string(f.server->port()); };
  for (const std::string host : {"127.0.0.1:%", "localhost:%", "LocalHost:%", "127.0.0.1", "localhost", "[::1]:%", "[::1]"}) {
    Fixture f;
    std::string h = host;
    if (const size_t pct = h.find('%'); pct != std::string::npos) h.replace(pct, 1, port_of(f));
    CHECK(json::parse(f.client->Get("/api/auth-state", {{"Host", h}})->body)["local"] == true);
    auto r = f.client->Post("/api/setup", {{"Host", h}}, body, "application/json");
    REQUIRE(r);
    CHECK_MESSAGE(r->status == 200, h);
  }
}

TEST_CASE("encoder HTTP: a large form body is refused as the wrong type, not as over 1 MB") {
  Fixture f;
  // httplib refuses urlencoded bodies over 8 KB itself (413) before any handler runs
  auto r = f.client->Post("/api/setup", "password=" + std::string(9000, 'x'), "application/x-www-form-urlencoded");
  if (!r && kResetMayLoseAnswer) return;  // the refused body is unread at the close (see status_or_reset)
  REQUIRE(r);
  CHECK(r->status == 413);
  const std::string error = json::parse(r->body)["error"].get<std::string>();
  CHECK(error.find("application/json") != std::string::npos);
  CHECK(error.find("1 MB") == std::string::npos);
}

TEST_CASE("encoder HTTP: failed logins are throttled without holding a request thread") {
  Fixture f;
  f.setup_and_login();
  const int64_t t0 = bp::monotonic_ns();
  for (int i = 0; i < 5; ++i) CHECK(f.client->Post("/api/login", R"({"password":"zlehaslo123"})", "application/json")->status == 401);
  CHECK(bp::monotonic_ns() - t0 < 2'400'000'000);  // no sleeping per failure (5 x 500 ms would be 2.5 s)
  // the address is now refused for a while, even with the right password
  auto r = f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(r);
  CHECK(r->status == 429);
  CHECK(json::parse(r->body)["error"] == "zbyt wiele nieudanych prób, spróbuj za chwilę");
  // a session already open is not affected
  f.get("/api/config");
}

TEST_CASE("encoder HTTP: concurrent failed logins cannot outrun the throttle") {
  Fixture f;
  f.setup_and_login();
  check_login_burst(concurrent_wrong_logins(f.server->port(), 24), 24);
  CHECK(f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json")->status == 429);
  f.get("/api/config");
}

TEST_CASE("encoder HTTP: only one first password, even when set concurrently") {
  Fixture f;
  std::atomic<int> ok{0}, conflict{0};
  std::vector<std::thread> threads;
  for (int i = 0; i < 4; ++i) {  // within httplib's listen backlog of 5
    threads.emplace_back([&, i] {
      httplib::Client c(kLoopback, f.server->port());
      c.set_read_timeout(10, 0);
      auto r = c.Post("/api/setup", json{{"password", "haslo-nr-" + std::to_string(i)}}.dump(), "application/json");
      if (r && r->status == 200) ++ok;
      if (r && r->status == 409) ++conflict;
      if (!r || (r->status != 200 && r->status != 409)) MESSAGE("setup " << i << ": " << (r ? std::to_string(r->status) + " " + r->body : httplib::to_string(r.error())));
    });
  }
  for (auto& t : threads) t.join();
  CHECK(ok == 1);
  CHECK(conflict == 3);
}

TEST_CASE("encoder HTTP: the live feed ends with its session; a password change ends the other sessions") {
  Fixture f;
  f.setup_and_login();

  // reads /api/live with `cookie` until the server ends it (true) or 5 s pass (false)
  auto watch = [&](const std::string& cookie, std::atomic<int>& events, std::atomic<bool>& ended) {
    httplib::Client c(kLoopback, f.server->port());
    c.set_read_timeout(10, 0);
    const int64_t deadline = bp::monotonic_ns() + 5'000'000'000;
    bool gave_up = false;
    c.Get("/api/live", httplib::Headers{{"Cookie", cookie}}, [&](const char*, size_t) {
      ++events;
      if (bp::monotonic_ns() > deadline) gave_up = true;
      return !gave_up;
    });
    ended = !gave_up;
  };

  {  // logout
    std::atomic<int> events{0};
    std::atomic<bool> ended{false};
    std::thread t([&] { watch(f.cookie(), events, ended); });
    REQUIRE(wait_for([&] { return events > 0; }, 3000));
    CHECK(f.client->Post("/api/logout", f.auth)->status == 200);
    t.join();
    CHECK(ended);
  }

  // two sessions; the second changes the password
  auto first = f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(first->status == 200);
  const std::string other = first->get_header_value("Set-Cookie").substr(0, first->get_header_value("Set-Cookie").find(';'));
  auto second = f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(second->status == 200);
  f.take_cookie(second);

  std::atomic<int> events{0};
  std::atomic<bool> ended{false};
  std::thread t([&] { watch(other, events, ended); });
  REQUIRE(wait_for([&] { return events > 0; }, 3000));
  auto change = f.post("/api/password", {{"current", kPassword}, {"password", "nowehaslo99"}});
  REQUIRE(change->status == 200);
  t.join();
  CHECK(ended);
  CHECK(f.client->Get("/api/config", httplib::Headers{{"Cookie", other}})->status == 401);
  // the session that changed the password goes on (with the cookie it was given)
  if (!change->get_header_value("Set-Cookie").empty()) f.take_cookie(change);
  f.get("/api/config");
}

TEST_CASE("encoder HTTP: a start that failed to bind can be retried") {
  be::EncoderEngine engine{[] {
    be::EncoderEngineOptions o;
    o.enable_ptp = false;
    return o;
  }()};
  std::string err;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  REQUIRE(engine.start(cfg, &err));
  auto taken = bp::TcpListener::listen(kLoopback, 0, &err);
  REQUIRE(taken);
  be::EncoderHttpServer server(engine, "");
  CHECK_FALSE(server.start(kLoopback, taken->port(), &err));
  CHECK(err.find("nie można otworzyć portu panelu") != std::string::npos);
  REQUIRE_MESSAGE(server.start(kLoopback, 0, &err), err);
  httplib::Client c(kLoopback, server.port());
  auto r = c.Get("/api/health");
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(c.Get("/api/config")->status == 401);
  server.stop();
}

TEST_CASE("encoder HTTP: a server stopped right after it started does not hang") {
  // httplib ignores a stop() that comes before its listen thread runs; start() waits for it
  be::EncoderEngine engine{[] {
    be::EncoderEngineOptions o;
    o.enable_ptp = false;
    return o;
  }()};
  std::string err;
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  REQUIRE(engine.start(cfg, &err));
  for (int i = 0; i < 50; ++i) {
    be::EncoderHttpServer server(engine, "");
    REQUIRE_MESSAGE(server.start(kLoopback, 0, &err), err);
    server.stop();  // returns: the listen thread has ended
  }
  {
    be::EncoderHttpServer server(engine, "");
    REQUIRE(server.start(kLoopback, 0, &err));
  }  // the destructor stops it as well
  engine.stop();
}

TEST_CASE("encoder service: the panel address file for the tray") {
  const std::string path = unique_path("panel");
  std::string err;
  REQUIRE_MESSAGE(be::write_panel_file(path, "127.0.0.1", 8070, &err), err);
  json j = json::parse(read_file(path));
  CHECK(j == json({{"bind", "127.0.0.1"}, {"port", 8070}}));
  REQUIRE(be::write_panel_file(path, "0.0.0.0", 8071, &err));
  j = json::parse(read_file(path));
  CHECK(j["bind"] == "0.0.0.0");
  CHECK(j["port"] == 8071);
  CHECK_FALSE(exists(path + ".tmp"));
  std::remove(path.c_str());
}

TEST_CASE("encoder service: panel.json lives in the public folder next to the configuration") {
  // the installer gives Users inheritable read access to public\ only (config.json stays private)
  CHECK(be::panel_file_path("C:\\ProgramData\\Bounce Encoder\\config.json") ==
        "C:\\ProgramData\\Bounce Encoder\\public\\panel.json");
  CHECK(be::panel_public_dir("C:\\ProgramData\\Bounce Encoder\\config.json") == "C:\\ProgramData\\Bounce Encoder\\public");
  CHECK(be::panel_file_path("/var/lib/enc/config.json") == "/var/lib/enc/public/panel.json");
  CHECK(be::panel_file_path("bounce-encoder-config.json") == "./public/panel.json");
  CHECK(be::panel_file_path("D:/test/moja.json") == "D:/test/public/panel.json");

  // write_panel_file creates the missing public folder and replaces the file in it
  struct TempDir {
    std::string path = "bam_enc_pubtest_" + std::to_string(bp::current_pid());
    ~TempDir() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  } temp;
  const std::string& dir = temp.path;
  REQUIRE(bp::ensure_directory(dir));
  const std::string config_path = dir + "/config.json";
  const std::string path = be::panel_file_path(config_path);
  std::string err;
  REQUIRE_MESSAGE(be::write_panel_file(path, "10.0.0.5", 8070, &err), err);
  REQUIRE_MESSAGE(be::write_panel_file(path, "10.0.0.6", 8071, &err), err);
  const json j = json::parse(read_file(path));
  CHECK(j == json({{"bind", "10.0.0.6"}, {"port", 8071}}));
  CHECK_FALSE(exists(path + ".tmp"));
  CHECK_FALSE(exists(dir + "/panel.json"));  // never next to config.json itself
}

TEST_CASE("encoder service: a missing data folder is created with the installer's protected access") {
  // the service's own folder: protected DACL, Administrators + SYSTEM only; public\ adds Users read
  const auto dirs = be::data_dirs("C:\\ProgramData\\Bounce Encoder\\config.json", true);
  REQUIRE(dirs.size() == 2);
  CHECK(dirs[0].path == "C:\\ProgramData\\Bounce Encoder");
  CHECK(dirs[0].sddl == "D:PAI(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)");
  CHECK(dirs[1].path == "C:\\ProgramData\\Bounce Encoder\\public");
  CHECK(dirs[1].sddl == "D:PAI(A;OICI;FA;;;BA)(A;OICI;FA;;;SY)(A;OICI;FRFX;;;BU)");
  // the installer sets the same DACL on the folder
  const std::string nsi = read_file(BAM_TEST_DATA "/../../installer/nsis/BounceEncoder-setup.nsi");
  CHECK(nsi.find(std::string("!define FOLDER_SDDL \"") + be::kDataDirSddl + "\"") != std::string::npos);
  // a configuration elsewhere (--config, POSIX) gets no SDDL
  const auto plain = be::data_dirs("bounce-encoder-config.json", false);
  REQUIRE(plain.size() == 2);
  CHECK(plain[0].path == ".");
  CHECK(plain[0].sddl.empty());
  CHECK(plain[1].path == "./public");
  CHECK(plain[1].sddl.empty());

  struct TempDir {
    std::string path;
    ~TempDir() {
      std::error_code ec;
      std::filesystem::remove_all(path, ec);
    }
  };
  const std::string tag = std::to_string(bp::current_pid());
  TempDir temp{"bam_enc_datadir_" + tag};
  const std::string config_path = temp.path + "/config.json";
  std::string err;
  REQUIRE_MESSAGE(be::create_data_dirs(be::data_dirs(config_path, false), &err), err);
  REQUIRE_MESSAGE(be::create_data_dirs(be::data_dirs(config_path, false), &err), err);  // existing: fine
  CHECK(std::filesystem::is_directory(temp.path));
  CHECK(std::filesystem::is_directory(temp.path + "/public"));
#ifdef _WIN32
  // the real security descriptors, each on a folder of its own in the working directory (a
  // non-elevated test could not create a folder inside one that only Administrators may use)
  TempDir data{"bam_enc_datadir_a_" + tag}, pub{"bam_enc_datadir_p_" + tag};
  REQUIRE_MESSAGE(be::create_data_dirs({{data.path, be::kDataDirSddl}, {pub.path, be::kPublicDirSddl}}, &err), err);
  const std::vector<std::pair<std::string, DWORD>> expected = {{data.path, 2}, {pub.path, 3}};
  for (const auto& [path, aces] : expected) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const std::filesystem::path native(path);
    REQUIRE(GetNamedSecurityInfoW(native.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr,
                                  &sd) == ERROR_SUCCESS);
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    CHECK(GetSecurityDescriptorControl(sd, &control, &revision));
    CHECK_MESSAGE((control & SE_DACL_PROTECTED) != 0, path);  // nothing inherited from the parent
    CHECK(dacl != nullptr);
    if (dacl) {
      CHECK_MESSAGE(dacl->AceCount == aces, path);
    }
    LocalFree(sd);
  }
#endif
  CHECK_FALSE(be::create_data_dirs({{temp.path + "/missing-parent/x", ""}}, &err));
  CHECK(err.find("missing-parent") != std::string::npos);
}

TEST_CASE("encoder HTTP: a request hidden in a refused request's body is never executed") {
  Fixture f;
  const uint16_t port = f.server->port();
  auto password_set = [&] { return json::parse(f.client->Get("/api/auth-state")->body)["password_set"].get<bool>(); };
  // read-ahead boundaries, and next to them
  const std::vector<size_t> offsets = {4096, 4095, 4097, 8192, 2000};

  SUBCASE("(a) inside a text/plain body: 415, then the connection closes") {
    for (size_t offset : offsets) {
      CAPTURE(offset);
      const auto head = [](size_t n) { return head_with_length("POST", "/api/setup", "text/plain", n); };
      const RawExchange x = raw_exchange(port, hiding_request(head, offset, kLastRequest));
      CHECK(x.closed);
      CHECK(statuses_or_reset(x.statuses, 415));  // one request per connection: nothing after it is read
      CHECK_FALSE(password_set());
    }
  }
  SUBCASE("(b) behind a Content-Length over 1 MB: 413 and the server closes the connection") {
    for (size_t offset : offsets) {
      CAPTURE(offset);
      const auto head = [](size_t n) { return head_with_length("POST", "/api/setup", "application/json", n, "", "2000000"); };
      const RawExchange x = raw_exchange(port, hiding_request(head, offset, kLastRequest));
      CHECK(x.closed);
      CHECK(statuses_or_reset(x.statuses, 413));
      // the whole answer before the close; on Windows a reset may cut the body off after the status line
      if (!x.statuses.empty() && !kResetMayLoseAnswer) CHECK(x.text.find("za duża") != std::string::npos);
      CHECK_FALSE(password_set());
    }
  }
  SUBCASE("(c) inside a chunked body, or a body without Content-Length: 411 and the server closes the connection") {
    for (size_t offset : offsets) {
      CAPTURE(offset);
      const auto chunked = [](size_t n) {
        std::ostringstream hex;
        hex << std::hex << n;
        return "POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nTransfer-Encoding: chunked\r\n\r\n" +
               hex.str() + "\r\n";
      };
      RawExchange x = raw_exchange(port, hiding_request(chunked, offset, "\r\n0\r\n\r\n" + kLastRequest));
      CHECK(x.closed);
      CHECK(statuses_or_reset(x.statuses, 411));
      const auto no_length = [](size_t) {
        return std::string("POST /api/login HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n\r\n");
      };
      x = raw_exchange(port, hiding_request(no_length, offset, kLastRequest));
      CHECK(x.closed);
      CHECK(statuses_or_reset(x.statuses, 411));
      CHECK_FALSE(password_set());
    }
  }
  SUBCASE("(d) inside an unauthenticated request to a protected endpoint: 401, then the connection closes") {
    for (const std::string path : {"/api/stations", "/api/password", "/api/logout", "/api/config"}) {
      for (size_t offset : offsets) {
        CAPTURE(path);
        CAPTURE(offset);
        const auto head = [&](size_t n) { return head_with_length(path == "/api/config" ? "PUT" : "POST", path, "application/json", n); };
        const RawExchange x = raw_exchange(port, hiding_request(head, offset, kLastRequest));
        CHECK(x.closed);
        CHECK(statuses_or_reset(x.statuses, 401));
        CHECK_FALSE(password_set());
      }
    }
  }
}

TEST_CASE("encoder HTTP: an open live feed does not keep its session alive") {
  struct ResetClock {
    ~ResetClock() { be::testing::set_http_clock_offset_ns(0); }
  } reset;
  Fixture f;
  f.setup_and_login();
  constexpr int64_t hour = 3600LL * 1'000'000'000;
  std::atomic<int> events{0};
  std::atomic<bool> ended{false};
  std::thread t([&] {
    httplib::Client c(kLoopback, f.server->port());
    c.set_read_timeout(10, 0);
    const int64_t deadline = bp::monotonic_ns() + 8'000'000'000;
    bool gave_up = false;
    c.Get("/api/live", f.auth, [&](const char*, size_t) {
      ++events;
      gave_up = bp::monotonic_ns() > deadline;
      return !gave_up;
    });
    ended = !gave_up;
  });
  JoinOnExit join{t};
  REQUIRE(wait_for([&] { return events > 0; }, 3000));
  // 11 h 59 min later the feed still runs; a sliding check would now have moved the expiry on
  be::testing::set_http_clock_offset_ns(12 * hour - 60'000'000'000);
  const int seen = events;
  REQUIRE(wait_for([&] { return events > seen + 2; }, 3000));
  CHECK_FALSE(ended);
  // 12 h after the login (not after the last event) the session is over and the feed ends
  be::testing::set_http_clock_offset_ns(12 * hour + 1'000'000'000);
  REQUIRE(wait_for([&] { return ended.load(); }, 3000));
  t.join();
  CHECK(ended);
  CHECK(f.client->Get("/api/config", f.auth)->status == 401);
}

TEST_CASE("encoder HTTP: a login that checked the old password does not survive a password change") {
  struct ResetHook {
    ~ResetHook() { be::testing::set_login_verified_hook({}); }
  } reset;
  Fixture f;
  f.setup_and_login();  // the session that will change the password

  std::mutex m;
  std::condition_variable cv;
  bool in_login = false, changed = false;
  be::testing::set_login_verified_hook([&] {
    std::unique_lock lock(m);
    in_login = true;
    cv.notify_all();
    cv.wait_for(lock, std::chrono::seconds(5), [&] { return changed; });
  });
  int login_status = 0;
  std::string login_cookie;
  std::thread t([&] {
    httplib::Client c(kLoopback, f.server->port());
    c.set_read_timeout(10, 0);
    auto r = c.Post("/api/login", json{{"password", kPassword}}.dump(), "application/json");
    if (r) {
      login_status = r->status;
      login_cookie = r->get_header_value("Set-Cookie");
    }
  });
  JoinOnExit join{t};
  {
    std::unique_lock lock(m);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(5), [&] { return in_login; }));
  }
  auto change = f.post("/api/password", {{"current", kPassword}, {"password", "nowehaslo99"}});
  REQUIRE(change->status == 200);
  {
    std::lock_guard lock(m);
    changed = true;
  }
  cv.notify_all();
  t.join();
  be::testing::set_login_verified_hook({});
  CHECK(login_status == 401);
  CHECK(login_cookie.empty());
  f.take_cookie(change);
  f.get("/api/config");  // the session that changed it goes on
}

TEST_CASE("encoder HTTP: one request per connection, whatever httplib makes of a request") {
  Fixture f;
  const uint16_t port = f.server->port();
  auto password_set = [&] { return json::parse(f.client->Get("/api/auth-state")->body)["password_set"].get<bool>(); };
  const std::vector<size_t> offsets = {4096, 8192, 12288};  // httplib's 4 KB read-ahead boundaries
  // The first response only, then the server closes: the hidden setup copies are never parsed.
  auto check_vector = [&](const std::string& name, const std::function<std::string(size_t)>& head, const std::string& tail = "") {
    for (size_t offset : offsets) {
      CAPTURE(name);
      CAPTURE(offset);
      const RawExchange x = raw_exchange(port, hiding_request(head, offset, tail + kLastRequest));
      CHECK(x.closed);
      CHECK(x.statuses.size() <= 1);  // a reset may (rarely) cost the client even the first answer
      if (!x.statuses.empty()) CHECK(x.statuses[0] >= 400);
      CHECK_FALSE(password_set());
    }
  };
  auto with = [](std::string method, std::string headers) {
    return [method, headers](size_t n) {
      std::string h = headers;
      const std::string marker = "{n}";
      for (size_t p; (p = h.find(marker)) != std::string::npos;) h.replace(p, marker.size(), std::to_string(n));
      return method + " /api/setup HTTP/1.1\r\nHost: 127.0.0.1\r\n" + h + "\r\n";
    };
  };
  auto chunk_head = [](std::string method, std::string headers) {
    return [method, headers](size_t n) {
      std::ostringstream hex;
      hex << std::hex << n;
      return method + " /api/setup HTTP/1.1\r\nHost: 127.0.0.1\r\n" + headers + "Transfer-Encoding: chunked\r\n\r\n" + hex.str() + "\r\n";
    };
  };
  const std::string chunk_end = "\r\n0\r\n\r\n";

  SUBCASE("(1) multipart/form-data without a boundary, and with a malformed part") {
    check_vector("multipart, no boundary", with("POST", "Content-Type: multipart/form-data\r\nContent-Length: {n}\r\n"));
    check_vector("multipart, bad part", with("POST", "Content-Type: multipart/form-data; boundary=xyz\r\nContent-Length: {n}\r\n"));
  }
  SUBCASE("(2) Content-Encoding gzip and br") {
    check_vector("gzip", with("POST", "Content-Type: application/json\r\nContent-Encoding: gzip\r\nContent-Length: {n}\r\n"));
    check_vector("br", with("POST", "Content-Type: application/json\r\nContent-Encoding: br\r\nContent-Length: {n}\r\n"));
  }
  SUBCASE("(3) HEAD with a chunked body, a Content-Length over 1 MB, two Content-Lengths") {
    check_vector("HEAD chunked", chunk_head("HEAD", ""), chunk_end);
    check_vector("HEAD > 1 MB", with("HEAD", "Content-Length: 2000000\r\n"));
    check_vector("HEAD two lengths", with("HEAD", "Content-Length: {n}\r\nContent-Length: {n}\r\n"));
  }
  SUBCASE("(4) Range with a Content-Length over 1 MB and with a chunked body") {
    for (const std::string range : {"bytes=0-", "bytes=-5"}) {
      check_vector("Range " + range + " > 1 MB",
                   with("POST", "Content-Type: application/json\r\nRange: " + range + "\r\nContent-Length: 2000000\r\n"));
      check_vector("Range " + range + " chunked", chunk_head("POST", "Content-Type: application/json\r\nRange: " + range + "\r\n"), chunk_end);
    }
  }
  SUBCASE("(5) pipelining: two requests on one connection, only the first is answered") {
    const std::string get = "GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
    const RawExchange x = raw_exchange(port, get + get);
    CHECK(x.closed);
    CHECK(x.statuses == std::vector<int>{200});
  }
}

TEST_CASE("encoder HTTP: methods, encodings, ranges and body types outside the allowlist are refused") {
  Fixture f;
  const uint16_t port = f.server->port();
  CHECK(raw_status(port, "HEAD /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n") == 405);
  CHECK(raw_status(port, "OPTIONS /api/setup HTTP/1.1\r\nHost: 127.0.0.1\r\nOrigin: http://example.com\r\n\r\n") == 405);
  CHECK(status_or_reset(
      raw_status(port, "PATCH /api/config HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nContent-Length: 2\r\n\r\n{}"), 405));
  CHECK(status_or_reset(raw_status(port, "POST /api/setup HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                         "Content-Encoding: identity\r\nContent-Length: 2\r\n\r\n{}"),
                        415));
  CHECK(raw_status(port, "GET /api/health HTTP/1.1\r\nHost: 127.0.0.1\r\nRange: bytes=0-10\r\n\r\n") == 416);
  // the JSON media type exactly; a charset parameter is fine, anything else is not
  auto setup = [&](const std::string& type) {
    const std::string body = json{{"password", "x"}}.dump();  // too short: 400 once the type is accepted
    return raw_status(port, "POST /api/setup HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: " + type + "\r\nContent-Length: " +
                                std::to_string(body.size()) + "\r\n\r\n" + body);
  };
  CHECK(setup("application/json") == 400);
  CHECK(setup("Application/JSON; charset=UTF-8") == 400);
  CHECK(setup("application/json;charset=utf-8") == 400);
  CHECK(setup("application/jsonx") == 415);
  CHECK(setup("application/json; boundary=x") == 415);
  CHECK(status_or_reset(setup("multipart/form-data; boundary=x"), 415));  // refused on its headers (body unread)
  CHECK(setup("text/plain") == 415);
  CHECK(json::parse(f.client->Get("/api/auth-state")->body)["password_set"] == false);
  // the panel files still answer, and the live feed still runs on its own connection
  CHECK(f.client->Get("/")->status == 200);
}
// ---- Stereo Tool processing API (Bounce Encoder 1.1) ----

namespace {

namespace fs = std::filesystem;

// test keys only, never a real one
constexpr const char* kStationKey = "<FAKE-HTTP-STATION-KEY-77>";
constexpr const char* kDefaultKey = "<FAKE-HTTP-DEFAULT-KEY-88>";

// A key, with or without its brackets, anywhere in `text`.
bool has_key(const std::string& text) {
  for (const std::string k : {kStationKey, kDefaultKey})
    if (text.find(k) != std::string::npos || text.find(k.substr(1, k.size() - 2)) != std::string::npos) return true;
  return false;
}

// A stereotool folder of its own for a test server.
struct StFolder {
  std::string path;
  explicit StFolder(const std::string& tag) {
    path = (fs::temp_directory_path() / ("bam_enc_http_st_" + tag + "_" + std::to_string(bp::current_pid()))).string();
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  ~StFolder() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
  StFolder(const StFolder&) = delete;
  StFolder& operator=(const StFolder&) = delete;
  std::vector<std::string> files() const {  // every file under it, relative
    std::vector<std::string> out;
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(path, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
      if (it->is_regular_file()) out.push_back(fs::relative(it->path(), path).generic_string());
    return out;
  }
};

std::string fake_sts(double gain, int latency) {
  char buf[96];
  std::snprintf(buf, sizeof buf, "[FakeStereoTool]\ngain=%.9g\nlatency=%d\n", gain, latency);
  return buf;
}

json upload_body(const std::string& name, const std::string& data) { return {{"name", name}, {"data_base64", be::testing::base64(data)}}; }

// A station with processing and nothing else (no inputs: it mixes silence; no streams).
json processing_station(const std::string& name, bool enabled, const std::string& preset, const std::string& key) {
  // one AES input that goes through Stereo Tool (1.6: the inputs' flags say what is processed)
  return {{"name", name},
          {"enabled", enabled},
          {"inputs", json::array({{{"enabled", true},
                                   {"sdp", loopback_sdp("Wejscie", "239.69.230.1", 15230)},
                                   {"latency_us", 20000},
                                   {"processing", true}}})},
          {"processing", {{"enabled", true}, {"preset", preset}, {"license_key", key}}}};
}

std::string url_path(const std::string& name) {  // a preset name in a path (only spaces need it here)
  std::string out;
  for (char ch : name) out += ch == ' ' ? std::string("%20") : std::string(1, ch);
  return "/api/stereotool/presets/" + out;
}

}  // namespace

TEST_CASE("encoder HTTP: every Stereo Tool route needs a session") {
  Fixture f;
  f.setup_and_login();
  httplib::Client anon(kLoopback, f.server->port());
  CHECK(anon.Get("/api/stereotool")->status == 401);
  CHECK(anon.Get("/api/stereotool/presets")->status == 401);
  CHECK(anon.Get("/api/stereotool/presets/FM.sts")->status == 401);
  CHECK(anon.Delete("/api/stereotool/presets/FM.sts")->status == 401);
  CHECK(anon.Post("/api/stereotool/presets", upload_body("FM.sts", "x").dump(), "application/json")->status == 401);
  CHECK(anon.Post("/api/stations/s1/processing/save-preset", R"({"name":"A.sts"})", "application/json")->status == 401);
  CHECK(anon.Post("/api/stations/s1/processing/restart", "", "application/json")->status == 401);
  CHECK(anon.Get("/api/stations/s1/processing/web-password")->status == 401);
  // JSON only, on every route
  CHECK(f.client->Post("/api/stereotool/presets", f.auth, upload_body("FM.sts", "x").dump(), "text/plain")->status == 415);
  CHECK(f.client->Post("/api/stations/s1/processing/save-preset", f.auth, R"({"name":"A.sts"})", "text/plain")->status == 415);
  CHECK(f.client->Post("/api/stations/s1/processing/restart", f.auth, "x", "text/plain")->status == 415);
}

#ifdef BAM_FAKE_STEREOTOOL_PATH

TEST_CASE("encoder HTTP: Stereo Tool presets are uploaded, listed, downloaded and deleted, with sanitised names and limits") {
  fake_st::UseFake use;
  StFolder dir("presets");
  Fixture f(dir.path);
  f.setup_and_login();

  json st = f.get("/api/stereotool");
  CHECK(st["library"]["available"] == true);  // the fake, looked for by this request
  CHECK(st["library"]["checked"] == true);
  CHECK(st["library"]["version"] == 11080);
  CHECK(st["library"]["version_text"] == "11.08");
  CHECK(st["library"]["abandoned"] == 0);
  CHECK(st["presets"].empty());
  CHECK(st["limits"]["max_preset_bytes"] == be::kMaxPresetBytes);
  CHECK(st["limits"]["max_presets"] == be::kMaxPresets);
  CHECK(st["limits"]["max_upload_bytes"] == be::kMaxPresetUploadBytes);
  CHECK(st["web_port_base"] == 8100);
  CHECK(st["default_key_set"] == false);
  CHECK(st["stations"].empty());
  CHECK(st["warnings"].empty());

  // upload
  auto r = f.post("/api/stereotool/presets", upload_body("FM Rock.sts", fake_sts(0.5, 128)));
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json out = json::parse(r->body);
  CHECK(out["ok"] == true);
  CHECK(out["preset"] == json{{"name", "FM Rock.sts"}, {"bytes", fake_sts(0.5, 128).size()}});
  REQUIRE(out["presets"].size() == 1);
  CHECK(out["presets"][0]["name"] == "FM Rock.sts");
  CHECK(out["presets"][0]["used_by"].empty());
  CHECK(f.get("/api/stereotool/presets")["presets"] == out["presets"]);

  // download, in any case
  json got = f.get(url_path("fm rock.STS"));
  CHECK(got["name"] == "FM Rock.sts");
  CHECK(got["bytes"] == fake_sts(0.5, 128).size());
  CHECK(got["data_base64"] == be::testing::base64(fake_sts(0.5, 128)));
  r = f.client->Get("/api/stereotool/presets/Brak.sts", f.auth);
  CHECK(r->status == 404);
  CHECK(json::parse(r->body)["code"] == "not_found");

  // a duplicate in another case
  r = f.post("/api/stereotool/presets", upload_body("fm rock.STS", "x"));
  CHECK(r->status == 409);
  CHECK(json::parse(r->body)["code"] == "exists");
  CHECK(json::parse(r->body)["field"] == "name");

  // names: refused, never quoted, nothing written anywhere
  const std::vector<std::string> before = dir.files();
  for (const std::string& bad : std::vector<std::string>{"../config.json", "..\\x.sts", "../../x.sts", "C:x.sts", "a/b.sts", "a\\b.sts", "CON.sts", "nul.sts",
                                "zażółć.sts", " spacja.sts", "x.txt", ".sts", "x.sts\nGET", std::string("x\0y.sts", 7),
                                std::string(kStationKey) + ".sts"}) {
    CAPTURE(bad);
    r = f.post("/api/stereotool/presets", upload_body(bad, "dane"));
    REQUIRE(r);
    CHECK(r->status == 400);
    const json e = json::parse(r->body);
    CHECK(e["code"] == "bad_name");
    CHECK(e["field"] == "name");
    CHECK(e["ok"] == false);
    if (bad.size() > 4) CHECK_MESSAGE(r->body.find(json(bad).dump().substr(1, bad.size() - 1)) == std::string::npos, r->body);
    CHECK_FALSE(has_key(r->body));
  }
  CHECK(dir.files() == before);
  CHECK_FALSE(exists((fs::path(dir.path).parent_path() / "config.json").string()));
  for (const json& bad : {json{{"data_base64", "eA=="}}, json{{"name", 5}, {"data_base64", "eA=="}}, json{{"name", ""}, {"data_base64", "eA=="}}}) {
    r = f.post("/api/stereotool/presets", bad);
    CHECK(r->status == 400);
    CHECK(json::parse(r->body)["field"] == "name");
  }
  CHECK(f.post("/api/stereotool/presets", json::array())->status == 400);
  CHECK(f.client->Post("/api/stereotool/presets", f.auth, "{nie json", "application/json")->status == 400);

  // the data: strict base64, not empty, at most 4 MB
  for (const std::string bad : {"eA", "eA=", "e A==", "eA==\n", "!!!!", "eA==eA==", "=eA=", "data:;base64,eA==",
                                 "eB==", "eHl="}) {
    CAPTURE(bad);
    r = f.post("/api/stereotool/presets", {{"name", "Zle.sts"}, {"data_base64", bad}});
    CHECK(r->status == 400);
    CHECK(json::parse(r->body)["code"] == "bad_data");
    CHECK(json::parse(r->body)["field"] == "data_base64");
  }
  r = f.post("/api/stereotool/presets", {{"name", "Zle.sts"}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["field"] == "data_base64");
  r = f.post("/api/stereotool/presets", {{"name", "Pusty.sts"}, {"data_base64", ""}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["code"] == "empty");
  // the base64 decoder against the encoder, every tail length
  for (const std::string& data : std::vector<std::string>{"a", "ab", "abc", "abcd", std::string("\0\xff\x10", 3)}) {
    const std::string name = "Dlugosc " + std::to_string(data.size()) + ".sts";
    REQUIRE_MESSAGE(f.post("/api/stereotool/presets", upload_body(name, data))->status == 200, name);
    CHECK(f.get(url_path(name))["data_base64"] == be::testing::base64(data));
    REQUIRE(f.client->Delete(url_path(name), f.auth)->status == 200);
  }
  const std::string max(be::kMaxPresetBytes, 'p');
  r = f.post("/api/stereotool/presets", upload_body("Duzy.sts", max + "p"));  // a body over 1 MB: only this route takes it
  REQUIRE(r);
  CHECK(r->status == 413);
  CHECK(json::parse(r->body)["code"] == "too_large");
  r = f.post("/api/stereotool/presets", upload_body("Duzy.sts", max));
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body.substr(0, 300));
  got = f.get(url_path("Duzy.sts"));
  CHECK(got["bytes"] == be::kMaxPresetBytes);
  CHECK(got["data_base64"].get<std::string>().size() == (be::kMaxPresetBytes + 2) / 3 * 4);
  r = f.post("/api/stereotool/presets", {{"name", "Za duzy.sts"}, {"data_base64", std::string((be::kMaxPresetBytes + 2) / 3 * 4 + 4, 'A')}});
  CHECK(r->status == 413);  // refused before decoding

  // traversal through the path: only names in the presets folder
  for (const std::string path : {"/api/stereotool/presets/..%2Fconfig.json", "/api/stereotool/presets/..%2F..%2Fx.sts",
                                 "/api/stereotool/presets/%2E%2E%2Fpresets%2FFM%20Rock.sts", "/api/stereotool/presets/a/b.sts"}) {
    CAPTURE(path);
    r = f.client->Get(path, f.auth);
    REQUIRE(r);
    CHECK(r->status == 404);
    CHECK(r->body.find("data_base64") == std::string::npos);
    r = f.client->Delete(path, f.auth);
    CHECK(r->status == 404);
  }
  CHECK(f.get("/api/stereotool")["presets"].size() == 2);

  // a preset a station uses (here a disabled one) cannot be deleted; the list says who uses it
  json cfg = f.get("/api/config");
  cfg["stations"] = json::array({processing_station("Radio Preset", false, "fm rock.sts", kStationKey)});
  r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  st = f.get("/api/stereotool");
  CHECK(st["presets"][0]["name"] == "Duzy.sts");  // sorted without regard to case
  CHECK(st["presets"][1]["used_by"] == json::array({{{"id", "s1"}, {"name", "Radio Preset"}}}));
  r = f.client->Delete(url_path("FM Rock.sts"), f.auth);
  CHECK(r->status == 409);
  CHECK(json::parse(r->body)["code"] == "in_use");
  CHECK_MESSAGE(json::parse(r->body)["error"].get<std::string>().find("„Radio Preset”") != std::string::npos, r->body);
  CHECK(f.get(url_path("FM Rock.sts"))["bytes"] == fake_sts(0.5, 128).size());
  r = f.put("/api/stations/s1", processing_station("Radio Preset", false, "Duzy.sts", ""));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  r = f.client->Delete(url_path("fm rock.sts"), f.auth);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  out = json::parse(r->body);
  CHECK(out["ok"] == true);
  REQUIRE(out["presets"].size() == 1);
  CHECK(out["presets"][0]["name"] == "Duzy.sts");
  CHECK(f.client->Delete(url_path("FM Rock.sts"), f.auth)->status == 404);
  CHECK_FALSE(has_key(f.get("/api/stereotool").dump()));
}

TEST_CASE("encoder HTTP: processing through the API: settings, status, save as preset, restart; the licence key never leaves") {
  fake_st::UseFake use;
  StFolder dir("processing");
  Fixture f(dir.path);
  f.setup_and_login();
  std::vector<std::string> bodies;  // every answer, scanned for the keys at the end
  auto keep = [&](httplib::Result res) {
    REQUIRE(res);
    bodies.push_back(res->body);
    return res;
  };
  REQUIRE(keep(f.post("/api/stereotool/presets", upload_body("Start.sts", fake_sts(0.5, 128))))->status == 200);

  // a preset that is not uploaded is refused for an enabled station, allowed for a disabled one
  json cfg = f.get("/api/config");
  cfg["stations"] = json::array({processing_station("Radio Brak", true, "Nie ma.sts", kStationKey)});
  auto r = keep(f.put("/api/config", cfg));
  CHECK(r->status == 400);
  json out = json::parse(r->body);
  CHECK(out["issues"][0]["field"] == "stations[0].processing.preset");
  CHECK_MESSAGE(out["error"].get<std::string>().find("nie jest wgrany") != std::string::npos, r->body);
  CHECK(out["warnings"].empty());
  CHECK(f.engine.config().stations.empty());
  cfg["stations"][0]["enabled"] = false;
  REQUIRE_MESSAGE(keep(f.put("/api/config", cfg))->status == 200, bodies.back());
  cfg = f.get("/api/config");
  cfg["stations"][0]["enabled"] = true;  // switching that station on needs the preset
  CHECK(keep(f.put("/api/config", cfg))->status == 400);

  // three stations with processing (one own key, two on the default key), one without
  cfg = f.get("/api/config");
  cfg["stereotool_default_key"] = kDefaultKey;
  cfg["stations"] = json::array({processing_station("Radio Jeden", true, "start.STS", kStationKey),
                                 processing_station("Radio Dwa", true, "Start.sts", ""),
                                 processing_station("Radio Trzy", true, "Start.sts", ""),
                                 {{"name", "Radio Bez"}, {"enabled", true}}});
  r = keep(f.put("/api/config", cfg));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  out = json::parse(r->body);
  CHECK(out["config"]["stereotool_default_key"] == "");
  CHECK(out["config"]["stereotool_default_key_set"] == true);
  CHECK(out["config"]["stations"][0]["processing"]["license_key"] == "");
  CHECK(out["config"]["stations"][0]["processing"]["license_key_set"] == true);
  CHECK(out["config"]["stations"][1]["processing"]["license_key_set"] == false);
  const std::vector<int> slots = {out["config"]["stations"][0]["processing"]["web_port_slot"].get<int>(),
                                  out["config"]["stations"][1]["processing"]["web_port_slot"].get<int>()};
  // the same default key on two stations: a warning naming both, never the key
  REQUIRE(out["warnings"].size() == 1);
  CHECK(out["warnings"][0]["field"] == "stations[2].processing.license_key");
  CHECK_MESSAGE(out["warnings"][0]["message"].get<std::string>().find("Radio Dwa") != std::string::npos, r->body);
  const std::string s1 = out["config"]["stations"][0]["id"], s4 = out["config"]["stations"][3]["id"];
  CHECK(f.file()["stations"][0]["processing"]["license_key"] == kStationKey);  // only the file holds it

  // the status: per station and the library
  const bool running = wait_for(
      [&] {
        const json s = f.get("/api/status");
        for (const json& station : s["stations"])
          if (station["processing"]["state"] != "running" && station["processing"]["enabled"] == true) return false;
        return true;
      },
      10000);
  REQUIRE(running);
  json status = f.get("/api/status");
  bodies.push_back(status.dump());
  const json& p = status["stations"][0]["processing"];
  CHECK(p["enabled"] == true);
  CHECK(p["preset"] == "start.STS");
  CHECK(p["reason_code"] == "");
  CHECK(p["reason"] == "");
  CHECK(p["latency_ms"] == doctest::Approx((128 + 240) / 48.0).epsilon(0.01));
  CHECK(p["license_valid"] == true);
  CHECK(p["unlicensed_features"] == "");
  CHECK(p["web_port"] == 8100 + slots[0]);
  CHECK(p["web_url"] == "http://127.0.0.1:" + std::to_string(8100 + slots[0]) + "/");
  CHECK(p["retries"] == 0);
  CHECK(p["retry_in_s"] == -1);
  CHECK(p.contains("cpu_pct"));
  CHECK(p.contains("queue_dropped_frames"));
  CHECK(status["stations"][3]["processing"]["state"] == "off");
  CHECK(status["stations"][3]["processing"]["enabled"] == false);
  CHECK(status["stations"][3]["processing"]["web_port"] == 0);
  CHECK(status["stereotool"]["available"] == true);
  CHECK(status["stereotool"]["version_text"] == "11.08");
  CHECK_FALSE(status["stereotool"].contains("path"));
  json st = f.get("/api/stereotool");
  bodies.push_back(st.dump());
  CHECK(st["default_key_set"] == true);
  CHECK(st["stations"][0]["license_key_set"] == true);
  CHECK(st["stations"][0]["web_port_slot"] == slots[0]);
  CHECK(st["stations"][0]["web_port"] == 8100 + slots[0]);
  CHECK(st["stations"][0]["web_port_active"] == 8100 + slots[0]);
  CHECK(st["stations"][1]["web_url"] == "http://127.0.0.1:" + std::to_string(8100 + slots[1]) + "/");
  CHECK(st["stations"][3]["processing_enabled"] == false);
  CHECK(st["stations"][3]["web_port_active"] == 0);
  CHECK(st["warnings"].size() == 1);
  CHECK(st["presets"][0]["used_by"].size() == 3);
  CHECK(fake_st::fake().text("create_key").has_value());  // the keys did reach Stereo Tool

  // save the running settings as a preset
  r = keep(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "Strojony.sts"}}));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  out = json::parse(r->body);
  CHECK(out["ok"] == true);
  CHECK(out["preset"]["name"] == "Strojony.sts");
  CHECK(out["presets"].size() == 2);
  {
    // what the instance runs with, then its .sts values (the fake writes them all)
    std::string saved;
    REQUIRE(f.engine.get_preset("Strojony.sts", &saved).ok());
    CHECK(saved.rfind(fake_sts(0.5, 128), 0) == 0);
    CHECK(out["preset"]["bytes"] == saved.size());
    CHECK(f.get(url_path("Strojony.sts"))["data_base64"] == be::testing::base64(saved));
  }
  auto refused = [&](httplib::Result res, int status, const std::string& code) {
    REQUIRE(res);
    bodies.push_back(res->body);
    CHECK_MESSAGE(res->status == status, res->body);
    CHECK_MESSAGE(json::parse(res->body)["code"] == code, res->body);
  };
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "STROJONY.sts"}}), 409, "exists");
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "../x.sts"}}), 400, "bad_name");
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", json::object()), 400, "bad_name");
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", json::array()), 400, "bad_request");
  refused(f.post("/api/stations/s99/processing/save-preset", {{"name", "Inny.sts"}}), 404, "no_station");
  refused(f.post("/api/stations/" + s4 + "/processing/save-preset", {{"name", "Inny.sts"}}), 409, "not_running");
  fake_st::fake().set("save_fails", 1);
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "Nieudany.sts"}}), 500, "failed");
  fake_st::fake().set("save_fails", 0);
  // a second save while one is under way: 409
  fake_st::fake().set("save_sleep_us", 800'000);
  std::thread first([&] {
    httplib::Client c(kLoopback, f.server->port());
    c.set_read_timeout(20, 0);
    c.Post("/api/stations/" + s1 + "/processing/save-preset", f.auth, json{{"name", "Pierwszy.sts"}}.dump(), "application/json");
  });
  JoinOnExit join_first{first};
  bp::sleep_ns(200'000'000);
  refused(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "Drugi.sts"}}), 409, "busy");
  first.join();
  fake_st::fake().set("save_sleep_us", 0);

  // restart
  r = keep(f.client->Post("/api/stations/" + s1 + "/processing/restart", f.auth, "", "application/json"));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["ok"] == true);
  refused(f.client->Post("/api/stations/s99/processing/restart", f.auth, "", "application/json"), 404, "no_station");
  refused(f.client->Post("/api/stations/" + s4 + "/processing/restart", f.auth, "", "application/json"), 409, "not_running");

  // an update without "processing" keeps it; a partial one changes only what it has
  r = keep(f.put("/api/stations/" + s1, {{"name", "Radio Jeden Nowe"}, {"enabled", true}}));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  be::EncoderConfig c = f.engine.config();
  CHECK(c.stations[0].name == "Radio Jeden Nowe");
  CHECK(c.stations[0].processing.enabled);
  CHECK(c.stations[0].processing.preset == "start.STS");
  CHECK(c.stations[0].processing.license_key == kStationKey);
  CHECK(c.stations[0].processing.web_port_slot == slots[0]);
  cfg = f.get("/api/config");
  for (json& station : cfg["stations"]) station.erase("processing");
  r = keep(f.put("/api/config", cfg));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  c = f.engine.config();
  for (size_t i = 0; i < 3; ++i) CHECK(c.stations[i].processing.enabled);
  CHECK(c.stations[1].processing.web_port_slot == slots[1]);
  r = keep(f.put("/api/stations/" + s1, {{"name", "Radio Jeden Nowe"}, {"enabled", true}, {"processing", {{"enabled", false}}}}));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  c = f.engine.config();
  CHECK_FALSE(c.stations[0].processing.enabled);
  CHECK(c.stations[0].processing.preset == "start.STS");
  CHECK(c.stations[0].processing.license_key == kStationKey);
  CHECK(c.stations[0].processing.web_port_slot == slots[0]);
  r = keep(f.put("/api/stations/" + s1, {{"processing", "wlaczony"}}));
  CHECK(r->status == 400);
  // the key goes only on request
  r = keep(f.put("/api/stations/" + s1, {{"name", "Radio Jeden Nowe"}, {"processing", {{"license_key_clear", true}}}}));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["config"]["stations"][0]["processing"]["license_key_set"] == false);
  CHECK(f.engine.config().stations[0].processing.license_key.empty());

  // nothing the server says carries a key: answers, the status, the live feed, the logs
  bodies.push_back(f.get("/api/config").dump());
  bodies.push_back(f.get("/api/status").dump());
  bodies.push_back(f.get("/api/logs").dump());
  {
    httplib::Client live(kLoopback, f.server->port());
    std::string first;
    live.Get("/api/live", f.auth, [&](const char* data, size_t n) {
      first.append(data, n);
      return first.find("\n\n") == std::string::npos;  // one event
    });
    CHECK(first.find("\"processing\"") != std::string::npos);
    bodies.push_back(first);
  }
  for (const auto& e : bam::Logger::instance().recent()) bodies.push_back(e.message);
  for (const std::string& b : bodies) CHECK_MESSAGE(!has_key(b), b.substr(0, 400));
}

// Stereo Tool's own web interface password (owner decision, final review): only a logged-in panel
// user gets it, on request; never in the status, the live feed, the configuration, the logs or a
// saved preset.
TEST_CASE("encoder HTTP: the Stereo Tool web interface password is given only on request, with a session") {
  fake_st::UseFake use;
  StFolder dir("webpw");
  Fixture f(dir.path);
  f.setup_and_login();
  REQUIRE(f.post("/api/stereotool/presets", upload_body("Start.sts", fake_sts(0.5, 128)))->status == 200);
  json cfg = f.get("/api/config");
  cfg["stations"] = json::array({processing_station("Radio Haslo", true, "Start.sts", kStationKey),
                                 {{"name", "Radio Bez"}, {"enabled", true}}});
  auto r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json out = json::parse(r->body);
  const std::string s1 = out["config"]["stations"][0]["id"], s2 = out["config"]["stations"][1]["id"];
  REQUIRE(wait_for([&] { return f.get("/api/status")["stations"][0]["processing"]["state"] == "running"; }, 10000));

  r = f.client->Get("/api/stations/" + s1 + "/processing/web-password", f.auth);
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string pw = json::parse(r->body)["password"];
  CHECK(pw.size() >= 16);
  CHECK(fake_st::fake().sts(("station-" + s1).c_str(), be::detail::st::kParamPassword0) == std::optional<std::string>(pw));
  CHECK(json::parse(r->body)["web_port"] == f.get("/api/status")["stations"][0]["processing"]["web_port"]);
  CHECK(r->get_header_value("Cache-Control") == "no-store");
  httplib::Client anon(kLoopback, f.server->port());
  CHECK(anon.Get("/api/stations/" + s1 + "/processing/web-password")->status == 401);
  r = f.client->Get("/api/stations/" + s2 + "/processing/web-password", f.auth);
  CHECK(r->status == 409);
  CHECK(json::parse(r->body)["code"] == "not_running");
  CHECK(f.client->Get("/api/stations/s99/processing/web-password", f.auth)->status == 404);

  // a restart keeps the worker's password
  REQUIRE(f.client->Post("/api/stations/" + s1 + "/processing/restart", f.auth, "", "application/json")->status == 200);
  REQUIRE(wait_for([&] { return f.get("/api/status")["stations"][0]["processing"]["state"] == "running"; }, 10000));
  CHECK(json::parse(f.client->Get("/api/stations/" + s1 + "/processing/web-password", f.auth)->body)["password"] == pw);

  // nowhere else: a saved preset, the status, the live feed, the configuration, the Stereo Tool page, the logs
  REQUIRE(f.post("/api/stations/" + s1 + "/processing/save-preset", {{"name", "Zapisany.sts"}})->status == 200);
  std::vector<std::string> bodies;
  std::string saved;
  REQUIRE(f.engine.get_preset("Zapisany.sts", &saved).ok());
  bodies.push_back(saved);
  bodies.push_back(f.get(url_path("Zapisany.sts")).dump());
  bodies.push_back(f.get("/api/status").dump());
  bodies.push_back(f.get("/api/config").dump());
  bodies.push_back(f.get("/api/stereotool").dump());
  bodies.push_back(f.get("/api/logs").dump());
  {
    httplib::Client live(kLoopback, f.server->port());
    std::string first;
    live.Get("/api/live", f.auth, [&](const char* data, size_t n) {
      first.append(data, n);
      return first.find("\n\n") == std::string::npos;  // one event
    });
    bodies.push_back(first);
  }
  for (const auto& e : bam::Logger::instance().recent()) bodies.push_back(e.message);
  for (const std::string& b : bodies) CHECK_MESSAGE(b.find(pw) == std::string::npos, b.substr(0, 300));
  CHECK(saved.find("sts.") != std::string::npos);  // the fake wrote its values (the password among them)
}

// The crash-loop guard (owner decision): a station held after an unclean end with processing gets
// its processing back when it is saved in the panel (or restarted by hand).
TEST_CASE("encoder HTTP: a save of a station held by the crash-loop guard brings its processing back") {
  fake_st::UseFake use;
  StFolder dir("guard");
  const std::string marker = (fs::path(dir.path) / "running.marker").string();
  Fixture f(dir.path, marker);
  f.setup_and_login();
  REQUIRE(f.post("/api/stereotool/presets", upload_body("Start.sts", fake_sts(0.5, 128)))->status == 200);
  json cfg = f.get("/api/config");
  cfg["stations"] = json::array({processing_station("Radio Jeden", true, "Start.sts", kStationKey),
                                 processing_station("Radio Dwa", true, "Start.sts", kDefaultKey)});
  auto r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json out = json::parse(r->body);
  const std::string s1 = out["config"]["stations"][0]["id"], s2 = out["config"]["stations"][1]["id"];
  // the service ends unclean while Stereo Tool runs, and starts again
  const be::EncoderConfig running_cfg = f.engine.config();
  f.engine.stop();
  write_file(marker, "processing=1\n");
  std::string err;
  REQUIRE_MESSAGE(f.engine.start(running_cfg, &err), err);
  json status = f.get("/api/status");
  for (int i : {0, 1}) {
    CHECK(status["stations"][i]["processing"]["state"] == "error");
    CHECK(status["stations"][i]["processing"]["reason_code"] == "previous_crash");
    CHECK_MESSAGE(status["stations"][i]["processing"]["reason"].get<std::string>().find("awaria przy poprzednim uruchomieniu") !=
                      std::string::npos,
                  status.dump());
  }
  // a save of the first station (as the panel sends it): its processing is back, the other one waits
  json station = f.get("/api/config")["stations"][0];
  r = f.put("/api/stations/" + s1, station);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(wait_for([&] { return f.get("/api/status")["stations"][0]["processing"]["state"] == "running"; }, 10000));
  CHECK(f.get("/api/status")["stations"][1]["processing"]["reason_code"] == "previous_crash");
  // "Uruchom ponownie processing" of the other
  r = f.client->Post("/api/stations/" + s2 + "/processing/restart", f.auth, "", "application/json");
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(wait_for([&] { return f.get("/api/status")["stations"][1]["processing"]["state"] == "running"; }, 10000));
}

TEST_CASE("encoder HTTP: a station replaced by one with an id in another case gets its own instance; a deleted station's folder goes") {
  fake_st::UseFake use;
  StFolder dir("replace");
  Fixture f(dir.path);
  f.setup_and_login();
  REQUIRE(f.post("/api/stereotool/presets", upload_body("P.sts", fake_sts(0.5, 64)))->status == 200);
  REQUIRE(f.post("/api/stations", processing_station("Stara", true, "P.sts", kStationKey))->status == 200);
  auto state_of = [&](const std::string& id) {
    const json status = f.get("/api/status");
    for (const json& st : status["stations"])
      if (st["id"] == id) return st["processing"]["state"].get<std::string>();
    return std::string("brak");
  };
  REQUIRE(wait_for([&] { return state_of("s1") == "running"; }, 10000));
  REQUIRE(fs::is_directory(fs::path(dir.path) / "station-s1"));
  json cfg = f.get("/api/config");
  json fresh = processing_station("Nowa", true, "P.sts", kDefaultKey);
  fresh["id"] = "S1";
  cfg["stations"] = json::array({fresh});
  auto r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["config"]["stations"][0]["id"] == "s2");
  REQUIRE(wait_for([&] { return state_of("s2") == "running"; }, 10000));
  CHECK(fake_st::fake().text("create_name") == std::optional<std::string>("station-s2"));
  CHECK(fake_st::fake().value("created") == 2);
  CHECK(wait_for([&] { return fake_st::fake().value("live") == 1; }, 5000));
  CHECK_FALSE(fs::exists(fs::path(dir.path) / "station-s1"));  // gone with its station
  CHECK(fs::is_directory(fs::path(dir.path) / "station-s2"));
  // a disabled station keeps its folder; deleting it removes it
  REQUIRE(f.put("/api/stations/s2", {{"name", "Nowa"}, {"enabled", false}})->status == 200);
  CHECK(wait_for([&] { return fake_st::fake().value("live") == 0; }, 5000));
  CHECK(fs::is_directory(fs::path(dir.path) / "station-s2"));
  REQUIRE(f.client->Delete("/api/stations/s2", f.auth)->status == 200);
  CHECK_FALSE(fs::exists(fs::path(dir.path) / "station-s2"));
  CHECK(fs::is_directory(fs::path(dir.path) / "presets"));
}

TEST_CASE("encoder HTTP: the status names no folder in the library error; the Stereo Tool page does") {
  fake_st::UseFake use;
  StFolder dir("nolib");
  StFolder empty("nolib-empty");
  fs::create_directories(empty.path);
  be::set_stereotool_library_dirs({empty.path});
  Fixture f(dir.path);
  f.setup_and_login();
  const json st = f.get("/api/stereotool");
  REQUIRE(st["library"]["available"] == false);
  CHECK_MESSAGE(st["library"]["error"].get<std::string>().find(empty.path) != std::string::npos, st.dump());
  const json status = f.get("/api/status");
  const std::string error = status["stereotool"]["error"];
  CHECK_MESSAGE(error.find(empty.path) == std::string::npos, error);
  CHECK_MESSAGE(error.find("folder") != std::string::npos, error);
  CHECK_FALSE(error.empty());
}

#endif  // BAM_FAKE_STEREOTOOL_PATH

TEST_CASE("encoder HTTP: only the preset upload takes up to 6 MB, and only with a session; one request per connection holds for it") {
  StFolder dir("limits");
  Fixture f(dir.path);
  f.setup_and_login();
  const uint16_t port = f.server->port();
  const size_t big = 2'000'000;  // over the 1 MB of every other request
  auto head = [&](const std::string& method, const std::string& path, size_t n, const std::string& cookie, const std::string& type = "application/json") {
    return head_with_length(method, path, type, n, cookie);
  };
  auto ptp_domain = [&] { return f.engine.config().ptp_domain; };

  // with a session: a body over 1 MB is read and answered
  {
    const std::string data(1'200'000, 'd');
    auto r = f.post("/api/stereotool/presets", upload_body("Ponad 1 MB.sts", data));
    REQUIRE(r);
    REQUIRE_MESSAGE(r->status == 200, r->body.substr(0, 300));
  }
  // over 6 MB: refused on its headers
  CHECK(raw_status(port, head("POST", "/api/stereotool/presets", be::kMaxPresetUploadBytes + 1, f.cookie())) == 413);
  {
    const RawExchange x = raw_exchange(port, head("POST", "/api/stereotool/presets", be::kMaxPresetUploadBytes + 1, f.cookie()));
    CHECK(x.closed);
    CHECK(x.statuses == std::vector<int>{413});
    CHECK(x.text.find("najwyżej 6 MB") != std::string::npos);
  }
  // without a session (none, forged, logged out) an upload over 1 MB is refused on its headers with
  // 401, unread; on any other route or method 1 MB holds (413)
  for (const std::string& cookie : {std::string(), std::string("bounce_encoder_session=podrobiona")}) {
    CAPTURE(cookie);
    const RawExchange x = raw_exchange(port, head("POST", "/api/stereotool/presets", big, cookie));
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 401));
    if (!x.statuses.empty() && !kResetMayLoseAnswer) CHECK(x.text.find("wymagane logowanie") != std::string::npos);
  }
  for (const auto& [method, path] : std::vector<std::pair<std::string, std::string>>{{"PUT", "/api/config"},
                                                                                       {"POST", "/api/stations"},
                                                                                       {"POST", "/api/stereotool/presets/"},
                                                                                       {"POST", "/api/stereotool/presets/x.sts"},
                                                                                       {"POST", "/api/stereotool/presets/../presets"},
                                                                                       {"POST", "/API/stereotool/presets"},
                                                                                       {"PUT", "/api/stereotool/presets"},
                                                                                       {"DELETE", "/api/stereotool/presets"},
                                                                                       {"POST", "/api/stations/s1/processing/save-preset"},
                                                                                       {"POST", "/api/login"}}) {
    CAPTURE(method);
    CAPTURE(path);
    CHECK(status_or_reset(raw_status(port, head(method, path, big, f.cookie())), 413));
  }
  // a small upload without a session: read, then 401
  CHECK(raw_status(port, head("POST", "/api/stereotool/presets", 2, "") + "{}") == 401);
  // the session is checked when the headers come: an upload over 1 MB after logout is refused
  {
    Fixture g(dir.path + "-2");
    g.setup_and_login();
    const std::string cookie = g.cookie();
    REQUIRE(g.client->Post("/api/logout", g.auth, "", "application/json")->status == 200);
    const RawExchange x = raw_exchange(g.server->port(), head("POST", "/api/stereotool/presets", big, cookie));
    CHECK(statuses_or_reset(x.statuses, 401));
    std::error_code ec;
    fs::remove_all(dir.path + "-2", ec);
  }

  // requests hidden in an upload body, beyond the old 1 MB mark too, are never executed (each copy
  // an authenticated change that would set the PTP domain to 99)
  const std::string cookie = f.cookie();
  auto smuggled = [&](int) {
    const std::string body = R"({"ptp_domain":99})";
    return "PUT /api/config HTTP/1.0\r\nHost: 127.0.0.1\r\nCookie: " + cookie + "\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\n\r\n" + body + "\r\n";
  };
  const std::vector<size_t> offsets = {4096, 1024 * 1024, 1024 * 1024 + 4096, 3 * 1024 * 1024};
  for (size_t offset : offsets) {
    CAPTURE(offset);
    // (a) a body that is not JSON (text/plain): read, 415, closed
    RawExchange x = raw_exchange(port,
                                 hiding_request_with([&](size_t n) { return head("POST", "/api/stereotool/presets", n, cookie, "text/plain"); },
                                                     offset, smuggled, kLastRequest),
                                 10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 415));  // the request after it is left unread (one per connection)
    // (b) JSON type, not JSON: read, 400, closed
    x = raw_exchange(port, hiding_request_with([&](size_t n) { return head("POST", "/api/stereotool/presets", n, cookie); }, offset, smuggled,
                                               kLastRequest),
                     10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 400));
    // (c) without a session: over 1 MB refused unread, under it read; 401 and closed either way
    x = raw_exchange(port, hiding_request_with([&](size_t n) { return head("POST", "/api/stereotool/presets", n, ""); }, offset, smuggled,
                                               kLastRequest),
                     10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 401));
    // (d) chunked, (e) two lengths, (f) an encoding, (g) multipart: refused on the headers
    const auto with = [&](const std::string& extra, const std::string& type = "application/json") {
      return [&, extra, type](size_t n) {
        return "POST /api/stereotool/presets HTTP/1.1\r\nHost: 127.0.0.1\r\nCookie: " + cookie + "\r\nContent-Type: " + type + "\r\n" +
               extra + "Content-Length: " + std::to_string(n) + "\r\n\r\n";
      };
    };
    x = raw_exchange(port, hiding_request_with(with("Transfer-Encoding: chunked\r\n"), offset, smuggled, kLastRequest), 10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 411));
    x = raw_exchange(port, hiding_request_with(with("Content-Length: 5\r\n"), offset, smuggled, kLastRequest), 10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 400));
    x = raw_exchange(port, hiding_request_with(with("Content-Encoding: gzip\r\n"), offset, smuggled, kLastRequest), 10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 415));
    x = raw_exchange(port, hiding_request_with(with("", "multipart/form-data; boundary=xyz"), offset, smuggled, kLastRequest), 10000);
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 415));
    CHECK(ptp_domain() == 0);
  }
  // (h) pipelining after an accepted upload: only the first request is answered
  {
    const std::string body = upload_body("Pierwszy.sts", "dane").dump();
    const std::string second = upload_body("Drugi.sts", "dane").dump();
    const RawExchange x = raw_exchange(port, head("POST", "/api/stereotool/presets", body.size(), cookie) + body +
                                                 head("POST", "/api/stereotool/presets", second.size(), cookie) + second + smuggled(0));
    CHECK(x.closed);
    CHECK(statuses_or_reset(x.statuses, 200));
    const json presets = f.get("/api/stereotool/presets")["presets"];
    CHECK(presets.dump().find("Pierwszy.sts") != std::string::npos);
    CHECK(presets.dump().find("Drugi.sts") == std::string::npos);
  }
  // (i) no Content-Length, a Transfer-Encoding of any kind (identity too): 411 on the headers
  CHECK(status_or_reset(raw_status(port, "POST /api/stereotool/presets HTTP/1.1\r\nHost: 127.0.0.1\r\nCookie: " + cookie +
                                             "\r\nContent-Type: application/json\r\n\r\n{}"),
                        411));
  CHECK(status_or_reset(raw_status(port, "POST /api/stereotool/presets HTTP/1.1\r\nHost: 127.0.0.1\r\nCookie: " + cookie +
                                             "\r\nContent-Type: application/json\r\nTransfer-Encoding: identity\r\nContent-Length: 2\r\n\r\n{}"),
                        411));
  // (j) Expect: 100-continue: a refusal comes instead of the 100, so the client never sends the body
  auto expect = [&](const std::string& c, size_t n) {
    return "POST /api/stereotool/presets HTTP/1.1\r\nHost: 127.0.0.1\r\n" + (c.empty() ? std::string() : "Cookie: " + c + "\r\n") +
           "Content-Type: application/json\r\nExpect: 100-continue\r\nContent-Length: " + std::to_string(n) + "\r\n\r\n";
  };
  {
    RawExchange x = raw_exchange(port, expect("", big));
    CHECK(x.closed);
    CHECK(x.statuses == std::vector<int>{401});
    x = raw_exchange(port, expect(cookie, be::kMaxPresetUploadBytes + 1));
    CHECK(x.closed);
    CHECK(x.statuses == std::vector<int>{413});
    const std::string body = upload_body("Po 100.sts", "dane").dump();
    x = raw_exchange(port, expect(cookie, body.size()) + body);
    CHECK(x.closed);
    CHECK(x.statuses == std::vector<int>{100, 200});
    // screened twice (before the 100 and at routing), its security headers are sent once
    auto count = [&](const std::string& what) {
      size_t n = 0;
      for (size_t at = x.text.find(what); at != std::string::npos; at = x.text.find(what, at + 1)) ++n;
      return n;
    };
    CHECK(count("X-Frame-Options: DENY") == 1);
    CHECK(count("X-Content-Type-Options: nosniff") == 1);
    CHECK(count("Cache-Control: no-store") == 1);
  }
  // (k) the path spelled with %2F is the same route and the same limit; a different path is not
  {
    const std::string data(1'200'000, 'e');
    const std::string body = upload_body("Przez 2F.sts", data).dump();
    const RawExchange x = raw_exchange(port, head("POST", "/api%2Fstereotool%2Fpresets", body.size(), cookie) + body, 10000);
    CHECK(statuses_or_reset(x.statuses, 200));
    CHECK(status_or_reset(raw_status(port, head("POST", "/api%2Fstereotool%2Fpresets", big, "")), 401));
    CHECK(status_or_reset(raw_status(port, head("POST", "/api/stereotool/presets%2F", big, cookie)), 413));
    CHECK(status_or_reset(raw_status(port, head("POST", "/api/stereotool/presets%00", big, cookie)), 413));
  }
  CHECK(ptp_domain() == 0);
  f.get("/api/config");  // still answering
}

TEST_CASE("encoder HTTP: an id the client gives never reuses a deleted id or an id in another case (ruling S4)") {
  Fixture f;
  f.setup_and_login();
  auto ids = [&] {
    std::vector<std::string> out;
    for (const auto& st : f.engine.config().stations) out.push_back(st.id);
    return out;
  };
  REQUIRE(f.post("/api/stations", station_json("A", false, "haslo-a", "/a.mp3"))->status == 200);
  // s1 replaced in one update by a station that names itself "S1": a new station, a new id
  json cfg = f.get("/api/config");
  json other = station_json("B", false, "haslo-b", "/b.mp3");
  other["id"] = "S1";
  cfg["stations"] = json::array({other});
  auto r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(ids() == std::vector<std::string>{"s2"});
  // a deleted id given back explicitly: a new one instead; an id never used is kept
  cfg = f.get("/api/config");
  cfg["stations"][0]["streams"][0]["password"] = "haslo-b";
  for (const char* id : {"s1", "radio"}) {
    json st = station_json(std::string("Jawny ") + id, false, "haslo-c", std::string("/") + id + ".mp3");
    st["id"] = id;
    cfg["stations"].push_back(st);
  }
  r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(ids() == std::vector<std::string>{"s2", "s3", "radio"});
  // a huge explicit number: numbering goes on past it and never comes back
  cfg = f.get("/api/config");
  json huge = station_json("Wielka", false, "haslo-d", "/d.mp3");
  huge["id"] = "s999999999";
  cfg["stations"] = json::array({huge});
  REQUIRE(f.put("/api/config", cfg)->status == 200);
  REQUIRE(f.post("/api/stations", station_json("Po niej", false, "haslo-e", "/e.mp3"))->status == 200);
  CHECK(ids() == std::vector<std::string>{"s999999999", "s1000000000"});
  REQUIRE(f.client->Delete("/api/stations/s1000000000", f.auth)->status == 200);
  REQUIRE(f.post("/api/stations", station_json("Kolejna", false, "haslo-f", "/f.mp3"))->status == 200);
  CHECK(ids() == std::vector<std::string>{"s999999999", "s1000000001"});
  // longer numbers too (ids are up to 32 characters)
  cfg = f.get("/api/config");
  json longer = station_json("Dluga", false, "haslo-g", "/g.mp3");
  longer["id"] = "s99999999999";
  cfg["stations"] = json::array({longer});
  REQUIRE(f.put("/api/config", cfg)->status == 200);
  REQUIRE(f.post("/api/stations", station_json("Za nia", false, "haslo-h", "/h.mp3"))->status == 200);
  CHECK(ids() == std::vector<std::string>{"s99999999999", "s100000000000"});
  // the largest number: what would come after it is refused, never wrapped back to a given id
  cfg = f.get("/api/config");
  json largest = station_json("Najwieksza", false, "haslo-i", "/i.mp3");
  largest["id"] = "s99999999999999999";
  cfg["stations"] = json::array({largest});
  REQUIRE(f.put("/api/config", cfg)->status == 200);
  r = f.post("/api/stations", station_json("Za nia", false, "haslo-j", "/j.mp3"));
  CHECK(r->status == 400);
  CHECK_MESSAGE(r->body.find("za duży numer") != std::string::npos, r->body);
  // and what to do about it (the panel shows the message as it is), naming the station that holds
  // the largest number and its Stereo Tool folder left behind by a new id
  CHECK_MESSAGE(r->body.find("next_station_number") != std::string::npos, r->body);
  CHECK_MESSAGE(json::parse(r->body)["error"].get<std::string>().find("„Najwieksza” z ręcznie nadanym identyfikatorem „s99999999999999999”") !=
                    std::string::npos,
                r->body);
  CHECK_MESSAGE(json::parse(r->body)["error"].get<std::string>().find("stereotool\\station-s99999999999999999") != std::string::npos,
                r->body);
  cfg = f.get("/api/config");
  cfg["stations"] = json::array({station_json("Zamiast", false, "haslo-k", "/k.mp3")});  // drops it, adds one
  r = f.put("/api/config", cfg);
  CHECK(r->status == 400);
  CHECK(ids() == std::vector<std::string>{"s99999999999999999"});
  for (const char* id : {"s100000000000000000", "s1234567890123456789"}) {
    json too_big = station_json("Za duza", false, "haslo-l", "/l.mp3");
    too_big["id"] = id;
    cfg = f.get("/api/config");
    cfg["stations"].push_back(too_big);
    CHECK(f.put("/api/config", cfg)->status == 400);
  }
}

TEST_CASE("encoder HTTP: deeply nested, container-heavy or very wide JSON is refused before it is parsed, even without a session") {
  Fixture f;
  const auto error_of = [](const httplib::Result& r) { return json::parse(r->body)["error"].get<std::string>(); };
  const auto login = [&](const std::string& body) { return f.client->Post("/api/login", body, "application/json"); };
  // a password is needed for /api/login to look at the body; /api/setup is the first one
  const std::string nested = std::string(500'000, '[') + std::string(500'000, ']');  // valid JSON, 1 MB
  const int64_t t0 = bp::monotonic_ns();
  auto r = f.client->Post("/api/setup", nested, "application/json");
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK_MESSAGE(error_of(r).find("zagnieżdż") != std::string::npos, r->body);
  CHECK(json::parse(f.client->Get("/api/auth-state")->body)["password_set"] == false);
  f.setup_and_login();
  r = login(nested);
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK_MESSAGE(error_of(r).find("zagnieżdż") != std::string::npos, r->body);
  // objects too
  std::string objects;
  for (int i = 0; i < 40; ++i) objects += "{\"a\":";
  objects += "1" + std::string(40, '}');
  r = login(objects);
  REQUIRE(r);
  CHECK(r->status == 400);
  // many small containers (a flat list of empty arrays)
  std::string flat = "[";
  for (int i = 0; i < 200'000; ++i) flat += i ? ",[]" : "[]";
  flat += "]";
  r = login(flat);
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK_MESSAGE(error_of(r).find("zbyt wiele") != std::string::npos, r->body);
  // a flat list of 1 MB of numbers, and an object of 90 000 keys (parsed in quadratic time)
  std::string numbers = "[0";
  while (numbers.size() < 1'000'000) numbers += ",0";
  numbers += "]";
  r = login(numbers);
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK_MESSAGE(error_of(r).find("zbyt wiele wartości") != std::string::npos, r->body);
  std::string keys = "{";
  for (int i = 0; i < 90'000; ++i) keys += (i ? ",\"k" : "\"k") + std::to_string(i) + "\":0";
  keys += "}";
  const int64_t t1 = bp::monotonic_ns();
  r = login(keys);
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK(bp::monotonic_ns() - t1 < 1'000'000'000);
  std::string wide = "{";  // under the value cap, over the members of one object
  for (int i = 0; i < 2'500; ++i) wide += (i ? ",\"k" : "\"k") + std::to_string(i) + "\":0";
  wide += "}";
  r = login(wide);
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK_MESSAGE(error_of(r).find("zbyt wiele pól") != std::string::npos, r->body);
  CHECK(bp::monotonic_ns() - t0 < 5'000'000'000);  // refused quickly: nothing was built
  // brackets, commas and colons in a string are not structure
  r = login(json{{"password", std::string(100'000, '[') + std::string(50'000, ',') + std::string(50'000, ':')}}.dump());
  REQUIRE(r);
  CHECK(r->status == 401);
  // 16 levels are fine, 17 are not
  const auto deep = [](int levels) {  // the object counts as one level
    return R"({"password":"zlehaslo123","x":)" + std::string(size_t(levels - 1), '[') + std::string(size_t(levels - 1), ']') + "}";
  };
  CHECK(login(deep(16))->status == 401);
  CHECK(login(deep(17))->status == 400);
  // the largest configuration there can be (16 stations, 3 inputs with SDP and 8 streams each)
  // still goes through, with room to spare under every cap
  auto cfg = f.get("/api/config");
  cfg["stations"] = json::array();
  for (int st = 0; st < be::kMaxStations; ++st) {
    json station = station_json("Radio " + std::to_string(st), false, "haslo123", "/r" + std::to_string(st) + "-0.mp3");
    station["inputs"] = json::array();
    for (int i = 0; i < be::kMaxInputsPerStation; ++i)
      station["inputs"].push_back({{"enabled", true},
                                   {"name", "Wejscie " + std::to_string(i)},
                                   {"sdp", loopback_sdp("Wejscie", "239.69.231." + std::to_string(st * 3 + i + 1), 15230)},
                                   {"gain_db", 0},
                                   {"delay_s", 0},
                                   {"latency_us", 20000}});
    const json stream = station["streams"][0];
    station["streams"] = json::array();
    for (int k = 0; k < be::kMaxStreamsPerStation; ++k) {
      json s2 = stream;
      s2["mount"] = "/r" + std::to_string(st) + "-" + std::to_string(k) + ".mp3";
      station["streams"].push_back(s2);
    }
    station["processing"] = {{"enabled", false}, {"preset", "Jakis preset.sts"}, {"license_key", ""}, {"web_port_slot", st}};
    cfg["stations"].push_back(station);
  }
  const std::string body = cfg.dump();
  CAPTURE(json_value_separators(body));
  CHECK(json_value_separators(body) * 3 < bam::http::kMaxJsonValues);  // three times the largest configuration fits
  r = f.put("/api/config", cfg);
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body.substr(0, 400));
  CHECK(f.engine.config().stations.size() == size_t(be::kMaxStations));
}

TEST_CASE("encoder HTTP: a login with a 100 KB password is answered within a second") {
  Fixture f;
  f.setup_and_login();
  const int64_t t0 = bp::monotonic_ns();
  auto r = f.client->Post("/api/login", json{{"password", std::string(100'000, 'x')}}.dump(), "application/json");
  REQUIRE(r);
  CHECK(r->status == 401);
  CHECK(bp::monotonic_ns() - t0 < 1'000'000'000);
}

TEST_CASE("encoder HTTP: AES67 output in the station API, the status and the SDP download") {
  Fixture f;
  f.setup_and_login();
  httplib::Client anon(kLoopback, f.server->port());

  json st = station_json("Radio Źródło", true, "zrodlo123");
  st["aes67_output"] = {{"enabled", false}, {"name", "Wyjście"}, {"address", "239.69.110.9"}, {"ptime_us", 4000}};
  auto r = f.post("/api/stations", st);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];

  SUBCASE("a PUT without aes67_output keeps the stored one, with it replaces it") {
    json body = station_json("Radio Źródło 2", true, "zrodlo123");
    r = f.put("/api/stations/" + id, body);
    REQUIRE_MESSAGE(r->status == 200, r->body);
    json a = f.file()["stations"][0]["aes67_output"];
    CHECK(a["name"] == "Wyjście");
    CHECK(a["address"] == "239.69.110.9");
    CHECK(a["ptime_us"] == 4000);
    CHECK(a["enabled"] == false);

    body["aes67_output"] = {{"enabled", false}, {"name", "Inne"}, {"address", "239.69.110.10"}, {"ptime_us", 1333}};
    r = f.put("/api/stations/" + id, body);
    REQUIRE_MESSAGE(r->status == 200, r->body);
    a = f.file()["stations"][0]["aes67_output"];
    CHECK(a["name"] == "Inne");
    CHECK(a["address"] == "239.69.110.10");
    CHECK(a["ptime_us"] == 1333);
  }

  SUBCASE("output off: status says off, the SDP is refused") {
    json s;
    REQUIRE(wait_for([&] { s = f.get("/api/status"); return s["stations"].size() == 1 && s["stations"][0]["running"] == true; }, 10000));
    CHECK(s["stations"][0]["aes67"]["state"] == "off");

    CHECK(anon.Get(("/api/stations/" + id + "/aes67.sdp").c_str())->status == 401);
    CHECK(f.client->Get("/api/stations/nope/aes67.sdp", f.auth)->status == 404);
    auto sdp = f.client->Get("/api/stations/" + id + "/aes67.sdp", f.auth);
    REQUIRE(sdp);
    CHECK(sdp->status == 409);
    const json e = json::parse(sdp->body);
    CHECK(e["code"] == "not_running");
    CHECK(!e["error"].get<std::string>().empty());
  }

  SUBCASE("output on: full status object and the SDP file") {
    st["aes67_output"]["enabled"] = true;
    r = f.put("/api/stations/" + id, st);
    REQUIRE_MESSAGE(r->status == 200, r->body);
    json a;
    REQUIRE(wait_for(
        [&] {
          a = f.get("/api/status")["stations"][0]["aes67"];
          return a["state"] == "sending";
        },
        10000));
    for (const char* k : {"state", "reason", "address", "name", "ptime_us", "output_latency_ms", "packets", "gaps", "send_errors", "conflict"})
      CHECK_MESSAGE(a.contains(k), k);
    CHECK(a["address"] == "239.69.110.9");
    CHECK(a["name"] == "Wyjście");
    CHECK(a["ptime_us"] == 4000);

    auto sdp = f.client->Get("/api/stations/" + id + "/aes67.sdp", f.auth);
    REQUIRE(sdp);
    CHECK_MESSAGE(sdp->status == 200, sdp->body);
    CHECK(sdp->get_header_value("Content-Type").rfind("application/sdp", 0) == 0);
    CHECK(sdp->get_header_value("Content-Disposition") == "attachment; filename=\"Radio Zrodlo.sdp\"");
    CHECK(sdp->body.rfind("v=0", 0) == 0);
  }

  SUBCASE("a station name with quotes and ../ gives a safe file name; CR/LF never gets that far") {
    json bad = station_json("Rad\r\nio", true, "zrodlo123");
    CHECK(f.post("/api/stations", bad)->status == 400);  // control characters are refused

    st["name"] = "Ra\"d../../io";
    st["aes67_output"]["enabled"] = true;
    r = f.put("/api/stations/" + id, st);
    REQUIRE_MESSAGE(r->status == 200, r->body);
    REQUIRE(wait_for([&] { return f.get("/api/status")["stations"][0]["aes67"]["state"] == "sending"; }, 10000));
    auto sdp = f.client->Get("/api/stations/" + id + "/aes67.sdp", f.auth);
    REQUIRE(sdp);
    CHECK_MESSAGE(sdp->status == 200, sdp->body);
    CHECK(sdp->get_header_value("Content-Disposition") == "attachment; filename=\"Ra_d.._.._io.sdp\"");
  }
}

// ---- the meter wall: public routes ----

namespace {

// One reader of /api/meters/live on its own thread and its own connection (read timeout 5 s). It
// keeps reading until `stop` is set or the server ends the feed; `status` is the HTTP status.
struct MeterFeed {
  std::atomic<bool> stop{false};
  std::atomic<bool> done{false};
  std::atomic<int> status{0};
  std::atomic<bool> ok{false};  // the response ended cleanly (terminating chunk received)
  std::atomic<int> error{-1};   // httplib::Error of the finished request
  std::mutex m;
  std::string text;
  std::thread thread;

  explicit MeterFeed(uint16_t port) {
    thread = std::thread([this, port] {
      httplib::Client c(kLoopback, port);
      c.set_read_timeout(5, 0);
      auto res = c.Get(
          "/api/meters/live",
          [this](const httplib::Response& r) {
            status = r.status;
            return true;
          },
          [this](const char* d, size_t n) {
            std::lock_guard lock(m);
            text.append(d, n);
            return !stop.load();
          });
      ok = static_cast<bool>(res);
      error = static_cast<int>(res.error());
      done = true;
    });
  }
  ~MeterFeed() { close(); }
  void close() {
    stop = true;
    if (thread.joinable()) thread.join();
  }
  bool has(const char* what) {
    std::lock_guard lock(m);
    return text.find(what) != std::string::npos;
  }
  std::string body() {
    std::lock_guard lock(m);
    return text;
  }
};

// One attempt to open a feed: the status the server answered (0: no answer). Reads one chunk and goes.
int try_meter_feed(uint16_t port, std::string* body = nullptr, const httplib::Headers& headers = {}) {
  httplib::Client c(kLoopback, port);
  c.set_read_timeout(5, 0);
  int status = 0;
  std::string got;
  c.Get(
      "/api/meters/live", headers,
      [&](const httplib::Response& r) {
        status = r.status;
        return true;
      },
      [&](const char* d, size_t n) {
        got.append(d, n);
        return false;
      });
  if (body) *body = got;
  return status;
}

constexpr int kFeedWaitMs = 20000;  // generous: the machine is often busy with other work

json meter_station_json(const std::string& name = "Radio Test") {
  json st = station_json(name, true, "zrodlo123");
  st["inputs"][0]["meter"] = true;
  st["meter_output"] = true;
  return st;
}

}  // namespace

TEST_CASE("encoder HTTP: meter wall routes are public, read only and carry no secrets") {
  Fixture f;
  // before the password: an empty layout, and a live feed that has no meters
  json m = json::parse(f.client->Get("/api/meters")->body);
  CHECK(m["version"] == 0);
  CHECK(m["reference_dbfs"] == -9);
  CHECK(m["groups"].empty());
  {
    std::string body;
    CHECK(try_meter_feed(f.server->port(), &body) == 200);
    CHECK(body.rfind("event: levels\ndata: {\"v\":0,\"m\":{}}\n\n", 0) == 0);
  }

  f.setup_and_login();
  REQUIRE(f.post("/api/stations", meter_station_json())->status == 200);
  // without the session cookie
  auto r = f.client->Get("/api/meters");
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(r->get_header_value("Cache-Control") == "no-store");
  m = json::parse(r->body);
  REQUIRE(m["groups"].size() == 1);
  CHECK(m["groups"][0]["station"] == "Radio Test");
  REQUIRE(m["groups"][0]["meters"].size() == 2);
  CHECK(m["groups"][0]["meters"][0] == json{{"key", "s0i0"}, {"label", "Wejscie"}, {"kind", "input"}});
  CHECK(m["groups"][0]["meters"][1] == json{{"key", "s0o"}, {"label", "wyjście"}, {"kind", "output"}});
  CHECK(m["reference_dbfs"] == -9);
  CHECK(m["version"].get<int>() >= 1);
  for (const char* secret : {"zrodlo123", "239.69.230.1", "15230", "v=0", "radio.mp3", "127.0.0.1", "source", "s1"})
    CHECK_MESSAGE(r->body.find(secret) == std::string::npos, secret);

  // the live feed without a session
  std::string live;
  auto lr = f.client->Get("/api/meters/live", [&](const char* d, size_t n) {
    live.append(d, n);
    return live.find("\n\n") == std::string::npos;
  });
  REQUIRE(live.rfind("event: levels\ndata: ", 0) == 0);
  const json ev = json::parse(live.substr(20, live.find("\n\n") - 20));
  CHECK(ev["v"] == m["version"]);
  REQUIRE(ev["m"].contains("s0i0"));
  CHECK(ev["m"]["s0i0"].size() == 3);
  CHECK(ev["m"]["s0o"].size() == 3);
  CHECK(ev["m"].size() == 2);
  for (const char* secret : {"zrodlo123", "239.69.230.1", "15230", "radio.mp3", "Radio Test"})
    CHECK_MESSAGE(live.find(secret) == std::string::npos, secret);

  // the routes read only: write methods are not public
  for (const char* path : {"/api/meters", "/api/meters/live"}) {
    CHECK(f.client->Post(path, "{}", "application/json")->status != 200);
    CHECK(f.client->Put(path, "{}", "application/json")->status != 200);
    CHECK(f.client->Delete(path)->status != 200);
  }
}

TEST_CASE("encoder HTTP: a meter feed ends with a layout event when the selection changes") {
  Fixture f;
  f.setup_and_login();
  json st = meter_station_json();
  auto r = f.post("/api/stations", st);
  REQUIRE(r->status == 200);
  const std::string id = json::parse(r->body)["id"];
  const uint64_t v0 = json::parse(f.client->Get("/api/meters")->body)["version"];

  MeterFeed feed(f.server->port());  // no cookie
  REQUIRE(wait_for([&] { return feed.has("event: levels"); }, kFeedWaitMs));
  CHECK(feed.status == 200);
  CHECK_FALSE(feed.done.load());

  st["meter_output"] = false;
  REQUIRE(f.put("/api/stations/" + id, st)->status == 200);
  REQUIRE(wait_for([&] { return feed.done.load(); }, kFeedWaitMs));  // the server ended it
  const std::string text = feed.body();
  const size_t at = text.rfind("event: layout\ndata: ");
  REQUIRE(at != std::string::npos);
  const json lay = json::parse(text.substr(at + 20, text.find("\n\n", at) - at - 20));
  const json now = json::parse(f.client->Get("/api/meters")->body);
  CHECK(lay["v"] == now["version"]);
  CHECK(lay["v"].get<uint64_t>() > v0);
  CHECK(now["groups"][0]["meters"].size() == 1);  // the output is gone
  CHECK(text.find("event: levels", at) == std::string::npos);  // nothing after the layout event
  // The response ends with its terminating chunk: no incomplete-chunked-encoding error in a browser.
  CHECK(feed.ok.load());
  CHECK(feed.error.load() == static_cast<int>(httplib::Error::Success));
  feed.close();
}

TEST_CASE("encoder HTTP: at most 16 meter feeds") {
  Fixture f;
  f.setup_and_login();
  json st = meter_station_json();
  auto r = f.post("/api/stations", st);
  REQUIRE(r->status == 200);
  const std::string id = json::parse(r->body)["id"];
  const uint16_t port = f.server->port();

  // A feed that opens and gets levels. A slot that a closed client held is released when the server
  // notices that the client is gone (its next write fails: a moment), so an open may need a retry.
  const auto open_one = [&](std::unique_ptr<MeterFeed>& feed) {
    return wait_for(
        [&] {
          feed = std::make_unique<MeterFeed>(port);
          const bool ok = wait_for([&] { return feed->has("event: levels") || feed->done.load(); }, kFeedWaitMs);
          return ok && feed->status == 200;
        },
        kFeedWaitMs);
  };
  const auto open_all = [&](std::vector<std::unique_ptr<MeterFeed>>& feeds) {
    for (int i = 0; i < 16; ++i) {
      feeds.emplace_back();
      REQUIRE(open_one(feeds.back()));
    }
  };
  const auto close_all = [](std::vector<std::unique_ptr<MeterFeed>>& feeds) {
    for (auto& feed : feeds) feed->close();
    feeds.clear();
  };
  const auto seventeenth_is_refused = [&] {
    std::string body;
    CHECK(try_meter_feed(port, &body) == 503);
    CHECK(json::parse(body)["error"] == "Za dużo otwartych ekranów mierników (16)");
  };

  std::vector<std::unique_ptr<MeterFeed>> feeds;
  open_all(feeds);
  seventeenth_is_refused();

  // a feed that closes frees its slot: a new one gets in
  feeds[0]->close();
  REQUIRE(open_one(feeds[0]));
  seventeenth_is_refused();

  // every feed gone (clients closed): 16 more open, and the 17th is still refused (the counter
  // did not go below zero)
  close_all(feeds);
  open_all(feeds);
  seventeenth_is_refused();

  // every feed ended by the server (layout change): the slots come back too
  st["meter_output"] = false;
  REQUIRE(f.put("/api/stations/" + id, st)->status == 200);
  for (auto& feed : feeds) REQUIRE(wait_for([&] { return feed->done.load(); }, kFeedWaitMs));
  close_all(feeds);
  open_all(feeds);
  seventeenth_is_refused();
  close_all(feeds);
}

TEST_CASE("encoder HTTP: the meter routes answer only to an IP address, localhost or this computer's name") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", meter_station_json())->status == 200);
  const uint16_t port = f.server->port();
  const bp::ComputerNames own = bp::computer_names();
  REQUIRE_FALSE(own.bare.empty());
  const std::string refusal = "Ekran mierników jest dostępny tylko pod adresem IP albo nazwą tego komputera";
  const auto upper_case = [](std::string t) {
    for (char& c : t) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return t;
  };

  // Short timeouts everywhere: a regression (a refused feed that streams) must fail, not hang.
  // /api/meters/live is read through try_meter_feed, which stops after the first chunk.
  const auto get_meters = [&](const std::string& host) {
    httplib::Client c(kLoopback, port);
    c.set_read_timeout(5, 0);
    return c.Get("/api/meters", httplib::Headers{{"Host", host}});
  };
  // A feed slot of a test client that went is freed when the server notices (its next write fails),
  // so an allowed host may need a retry; a refusal never does.
  const auto feed_opens = [&](const std::string& host) {
    return wait_for([&] { return try_meter_feed(port, nullptr, {{"Host", host}}) == 200; }, kFeedWaitMs);
  };

  // the default Host of the client (127.0.0.1:<port>) passes on both routes
  CHECK(f.client->Get("/api/meters")->status == 200);
  CHECK(try_meter_feed(port) == 200);

  // allowed Host values: IPs, localhost, the computer's own names (ruling R12)
  std::vector<std::string> allowed = {"localhost", "LOCALHOST:1234", "Localhost", "[::1]:8070", "[::1]", "[fe80::1]:8070",
                                      "192.168.1.20", "192.168.1.20:8070", "10.0.0.1:80"};
  for (const std::string& bare : own.bare) {
    allowed.push_back(bare);
    allowed.push_back(upper_case(bare));
    allowed.push_back(bare + ":8070");
  }
  if (!own.dns_host.empty()) {
    allowed.push_back(own.dns_host + ".local");
    allowed.push_back(upper_case(own.dns_host) + ".LOCAL:8070");
    if (!own.dns_domain.empty()) {
      allowed.push_back(own.dns_host + "." + own.dns_domain);
      allowed.push_back(upper_case(own.dns_host + "." + own.dns_domain) + ":8070");
    } else {
      MESSAGE("this computer has no DNS domain: <name>.<domain> is not tested");
    }
  }
  for (const std::string& host : allowed) {
    auto r = get_meters(host);
    REQUIRE_MESSAGE(r, host);
    CHECK_MESSAGE(r->status == 200, host);
    CHECK_MESSAGE(feed_opens(host), host);
  }

  // refused Host values
  std::vector<std::string> refused = {"evil.example", "evil.example:8070", "127.0.0.1.evil.example", "1.2.3.evil.example",
                                      "999.1.1.1", "[evil]", "[::1", "", " ", "localhost.evil.example"};
  for (const std::string& bare : own.bare) {
    refused.push_back(bare + ".evil.example");
    refused.push_back(bare + "x");
    refused.push_back("x" + bare);
    refused.push_back(bare + ".local.evil.example");
    refused.push_back(bare + ".example.local");  // another name under .local is not this computer
  }
  if (!own.dns_host.empty() && !own.dns_domain.empty())
    refused.push_back(own.dns_host + "." + own.dns_domain + ".evil.example");
  for (const std::string& host : refused) {
    const std::string what = "Host: '" + host + "'";
    auto r = get_meters(host);
    REQUIRE_MESSAGE(r, what);
    CHECK_MESSAGE(r->status == 403, what);
    CHECK_MESSAGE(json::parse(r->body)["error"] == refusal, what);
    std::string body;
    CHECK_MESSAGE(try_meter_feed(port, &body, {{"Host", host}}) == 403, what);
    CHECK_MESSAGE(body.find("event:") == std::string::npos, what);
    const json err = json::parse(body, nullptr, false);
    CHECK_MESSAGE((err.is_object() && err.value("error", "") == refusal), what);
  }

  // refused feeds take no slot: after many refusals a normal feed opens, and so do 16 at once
  for (int i = 0; i < 20; ++i) CHECK(try_meter_feed(port, nullptr, {{"Host", "evil.example"}}) == 403);
  std::vector<std::unique_ptr<MeterFeed>> feeds;
  // (a slot of a feed that a test client closed is freed when the server notices: a retry may be needed)
  for (int i = 0; i < 16; ++i) {
    REQUIRE(wait_for(
        [&] {
          feeds.push_back(std::make_unique<MeterFeed>(port));
          const bool ok = wait_for([&] { return feeds.back()->has("event: levels") || feeds.back()->done.load(); }, kFeedWaitMs);
          if (ok && feeds.back()->status == 200) return true;
          feeds.pop_back();
          return false;
        },
        kFeedWaitMs));
  }
  CHECK(try_meter_feed(port) == 503);
  for (auto& feed : feeds) feed->close();

  // the other routes do not look at the Host
  for (const char* path : {"/api/health", "/api/auth-state", "/"}) {
    httplib::Client c(kLoopback, port);
    c.set_read_timeout(5, 0);
    auto r = c.Get(path, httplib::Headers{{"Host", "evil.example"}});
    REQUIRE_MESSAGE(r, path);
    CHECK_MESSAGE(r->status == 200, path);
  }
}

TEST_CASE("encoder HTTP: a meter feed ends when the server stops") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", meter_station_json())->status == 200);
  MeterFeed feed(f.server->port());
  REQUIRE(wait_for([&] { return feed.has("event: levels"); }, kFeedWaitMs));
  f.server->stop();
  REQUIRE(wait_for([&] { return feed.done.load(); }, kFeedWaitMs));
  feed.close();
}

// ---- Bounce Encoder 1.4: Icecast input and station source in the API, configuration export and import ----

namespace {

// A station with an Icecast input (nothing listens on 127.0.0.1:1; the input is the main source with
// failover when it is enabled, else the AES67 inputs are).
json icecast_station_json(const std::string& name, bool input_enabled, const std::string& input_password,
                          const std::string& stream_password = "haslo-strumienia", const std::string& mount = "/radio.mp3") {
  json st = station_json(name, true, stream_password, mount);
  st["icecast_input"] = {{"enabled", input_enabled},
                         {"url", "http://127.0.0.1:1/zrodlo.mp3"},
                         {"user", "uzytkownik-wejscia"},
                         {"password", input_password},
                         {"gain_db", 3.0},
                         {"delay_s", 0.5},
                         {"meter", true}};
  // the main source "icecast" and failover need the input switched on
  st["source"] = {{"primary", input_enabled ? "icecast" : "aes67"},
                  {"failover", input_enabled},
                  {"silence_dbfs", -40},
                  {"silence_s", 5},
                  {"return_s", 20}};
  st["processing"] = {{"enabled", false}, {"sources", {{"aes67", true}, {"icecast", true}}}};
  return st;
}

// every secret of icecast_station_json / station_json as a plain string, for "never in this text" checks
const char* const kSecrets[] = {"haslo-strumienia", "haslo-wejscia", "klucz-stereo-tool", "domyslny-klucz"};

void check_no_secrets(const std::string& text, const std::string& where) {
  for (const char* secret : kSecrets) CHECK_MESSAGE(text.find(secret) == std::string::npos, where << " contains " << secret);
}

}  // namespace

TEST_CASE("encoder HTTP: status carries the station source and the Icecast input, without credentials") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", icecast_station_json("Radio Źródło", true, "haslo-wejscia"));
  REQUIRE_MESSAGE(r->status == 200, r->body);

  json st;
  REQUIRE(wait_for(
      [&] {
        const json s = f.get("/api/status");
        if (s["stations"].size() != 1 || s["stations"][0]["running"] != true) return false;
        st = s["stations"][0];
        return st["icecast_input"]["state"] == "error";  // nothing listens on 127.0.0.1:1
      },
      10000));

  // the main source is Icecast and plays; failover has not switched (nothing else is ok either)
  const json src = st["source"];
  CHECK(src["primary"] == "icecast");
  CHECK(src["playing"] == "icecast");
  CHECK(src["on_backup"] == false);
  CHECK(src["reason"] == "");

  const json in = st["icecast_input"];
  for (const char* k : {"state", "error", "retry_in_s", "codec", "sample_rate", "channels", "bitrate_kbps", "fill_ms", "ratio_ppm", "overflows",
                        "underruns", "reconnects", "peak_db"})
    CHECK_MESSAGE(in.contains(k), k);
  CHECK(in["state"] == "error");
  CHECK_FALSE(in["error"].get<std::string>().empty());  // the error and the countdown are separate fields
  CHECK(in["retry_in_s"].is_number_integer());
  CHECK(in["peak_db"].is_array());
  CHECK(in["peak_db"].size() == 2);

  // no address, user or password anywhere in the status
  const std::string text = f.client->Get("/api/status", f.auth)->body;
  check_no_secrets(text, "/api/status");
  CHECK(text.find("uzytkownik-wejscia") == std::string::npos);
  CHECK(text.find("zrodlo.mp3") == std::string::npos);

  // a station without the input: state off, AES67 plays
  r = f.post("/api/stations", station_json("Bez wejścia", true, "x", "/drugi.mp3"));
  REQUIRE(r->status == 200);
  const std::string id2 = json::parse(r->body)["id"];
  json other;
  REQUIRE(wait_for(
      [&] {
        const json all = f.get("/api/status");
        for (const json& s : all["stations"])
          if (s["id"] == id2) {
            other = s;
            return true;
          }
        return false;
      },
      10000));
  CHECK(other["icecast_input"]["state"] == "off");
  CHECK(other["source"]["primary"] == "aes67");
  CHECK(other["source"]["playing"] == "aes67");
}

TEST_CASE("encoder HTTP: the Icecast input password stays on the server; a station update without the blocks keeps them") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", icecast_station_json("Radio", true, "haslo-wejscia"));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];
  CHECK(f.file()["stations"][0]["icecast_input"]["password"] == "haslo-wejscia");

  // the API form: empty password, password_set
  const std::string api = f.client->Get("/api/config", f.auth)->body;
  check_no_secrets(api, "GET /api/config");
  const json ic = json::parse(api)["stations"][0]["icecast_input"];
  CHECK(ic["password"] == "");
  CHECK(ic["password_set"] == true);
  check_no_secrets(r->body, "POST /api/stations answer");

  // a station object without "source", "icecast_input" and "processing": the stored blocks stay
  r = f.put("/api/stations/" + id, station_json("Radio nowa nazwa", true, "haslo-strumienia"));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json st = f.file()["stations"][0];
  CHECK(st["name"] == "Radio nowa nazwa");
  CHECK(st["icecast_input"]["password"] == "haslo-wejscia");
  CHECK(st["icecast_input"]["url"] == "http://127.0.0.1:1/zrodlo.mp3");
  CHECK(st["icecast_input"]["gain_db"] == 3.0);
  CHECK(st["source"]["primary"] == "icecast");
  CHECK(st["source"]["return_s"] == 20);
  CHECK(st["processing"]["sources"]["icecast"] == true);

  // a partial block changes only its keys and keeps the password (same server)
  json body = station_json("Radio nowa nazwa", true, "haslo-strumienia");
  body["icecast_input"] = {{"gain_db", -2.0}};
  body["source"] = {{"failover", false}};
  r = f.put("/api/stations/" + id, body);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  st = f.file()["stations"][0];
  CHECK(st["icecast_input"]["enabled"] == true);
  CHECK(st["icecast_input"]["gain_db"] == -2.0);
  CHECK(st["icecast_input"]["password"] == "haslo-wejscia");
  CHECK(st["icecast_input"]["user"] == "uzytkownik-wejscia");
  CHECK(st["source"]["failover"] == false);
  CHECK(st["source"]["primary"] == "icecast");

  // the same through PUT /api/config with the password left empty by the panel
  json cfg = f.get("/api/config");
  cfg["stations"][0]["icecast_input"]["gain_db"] = 6.0;
  r = f.put("/api/config", {{"stations", cfg["stations"]}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["stations"][0]["icecast_input"]["password"] == "haslo-wejscia");
  CHECK(f.file()["stations"][0]["icecast_input"]["gain_db"] == 6.0);

  // another server: the password is not carried over
  cfg = f.get("/api/config");
  cfg["stations"][0]["icecast_input"]["url"] = "http://localhost:1/inne.mp3";
  r = f.put("/api/config", {{"stations", cfg["stations"]}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["stations"][0]["icecast_input"]["password"] == "");
}

TEST_CASE("encoder HTTP: the config routes need a session") {
  Fixture f;
  f.setup_and_login();
  CHECK(f.client->Get("/api/config/export")->status == 401);
  CHECK(f.client->Get("/api/config/export?secrets=1")->status == 401);
  CHECK(f.client->Post("/api/config/import", "{}", "application/json")->status == 401);
  CHECK(f.client->Post("/api/config/import?dry_run=1", "{}", "application/json")->status == 401);
  CHECK(f.client->Get("/api/config/export", f.auth)->status == 200);
}

TEST_CASE("encoder HTTP: export without and with secrets") {
  Fixture f;
  f.setup_and_login();
  json st = icecast_station_json("Radio Źródło", false, "haslo-wejscia");
  st["processing"]["license_key"] = "<klucz-stereo-tool>";
  REQUIRE(f.post("/api/stations", st)->status == 200);
  REQUIRE(f.put("/api/config", {{"stereotool_default_key", "<domyslny-klucz>"}})->status == 200);
  const std::string hash = f.file()["password_hash"];
  REQUIRE(!hash.empty());

  auto lean = f.client->Get("/api/config/export?secrets=0", f.auth);
  REQUIRE(lean);
  REQUIRE(lean->status == 200);
  CHECK(lean->get_header_value("Cache-Control") == "no-store");
  CHECK(lean->get_header_value("Content-Type").find("application/json") == 0);
  const std::string disposition = lean->get_header_value("Content-Disposition");
  CHECK(std::regex_match(disposition, std::regex(R"(attachment; filename="bounce-encoder-[A-Za-z0-9 ._-]+-\d{4}-\d{2}-\d{2}\.json")")));
  for (unsigned char c : disposition) CHECK(c < 0x80);

  const json l = json::parse(lean->body);
  CHECK(l["export"]["version"] == be::kEncoderVersion);
  CHECK(l["export"]["computer"] == bp::computer_name());
  CHECK(l["export"]["secrets"] == false);
  CHECK(std::regex_match(l["export"]["date"].get<std::string>(), std::regex(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)")));
  CHECK_FALSE(l.contains("password_hash"));
  CHECK_FALSE(l.contains("next_station_number"));
  check_no_secrets(lean->body, "export without secrets");
  CHECK(lean->body.find(hash) == std::string::npos);
  CHECK(l["stations"][0]["streams"][0]["password"] == "");
  CHECK(l["stations"][0]["icecast_input"]["password"] == "");
  CHECK(l["stations"][0]["processing"]["license_key"] == "");
  CHECK(l["stereotool_default_key"] == "");
  CHECK(l["stations"][0]["icecast_input"]["url"] == "http://127.0.0.1:1/zrodlo.mp3");  // all else is there

  // no parameter = no secrets
  CHECK(f.client->Get("/api/config/export", f.auth)->body.find("haslo-strumienia") == std::string::npos);

  auto full = f.client->Get("/api/config/export?secrets=1", f.auth);
  REQUIRE(full);
  REQUIRE(full->status == 200);
  const json s = json::parse(full->body);
  CHECK(s["export"]["secrets"] == true);
  CHECK_FALSE(s.contains("password_hash"));
  CHECK_FALSE(s.contains("next_station_number"));
  CHECK(full->body.find(hash) == std::string::npos);
  CHECK(s["stations"][0]["streams"][0]["password"] == "haslo-strumienia");
  CHECK(s["stations"][0]["icecast_input"]["password"] == "haslo-wejscia");
  CHECK(s["stations"][0]["processing"]["license_key"] == "<klucz-stereo-tool>");
  CHECK(s["stereotool_default_key"] == "<domyslny-klucz>");

  CHECK(f.client->Get("/api/config/export?secrets=2", f.auth)->status == 400);
}

TEST_CASE("encoder HTTP: an export without secrets drops the query of the Icecast input address") {
  Fixture f;
  f.setup_and_login();
  json st = icecast_station_json("Radio Token", false, "haslo-wejscia");
  st["icecast_input"]["url"] = "http://127.0.0.1:1/zrodlo.mp3?token=tajny-token&x=1";
  REQUIRE(f.post("/api/stations", st)->status == 200);
  const json lean = json::parse(f.client->Get("/api/config/export?secrets=0", f.auth)->body);
  CHECK(lean["stations"][0]["icecast_input"]["url"] == "http://127.0.0.1:1/zrodlo.mp3");
  CHECK(f.client->Get("/api/config/export", f.auth)->body.find("tajny-token") == std::string::npos);
  // with secrets the address is exported as it is stored
  const json full = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  CHECK(full["stations"][0]["icecast_input"]["url"] == "http://127.0.0.1:1/zrodlo.mp3?token=tajny-token&x=1");
  // the station on the encoder keeps its query
  CHECK(f.file()["stations"][0]["icecast_input"]["url"] == "http://127.0.0.1:1/zrodlo.mp3?token=tajny-token&x=1");
}

TEST_CASE("encoder HTTP: an export imported on a fresh encoder gives the same stations") {
  json exported;
  {
    Fixture a;
    a.setup_and_login();
    REQUIRE(a.post("/api/stations", icecast_station_json("Radio Jeden", false, "haslo-wejscia"))->status == 200);
    REQUIRE(a.post("/api/stations", station_json("Radio Dwa", false, "haslo-strumienia", "/dwa.mp3"))->status == 200);
    exported = json::parse(a.client->Get("/api/config/export?secrets=1", a.auth)->body);
  }
  Fixture b;
  b.setup_and_login();
  const std::string hash_before = b.file()["password_hash"];

  auto dry = b.client->Post("/api/config/import?dry_run=1", b.auth, exported.dump(), "application/json");
  REQUIRE(dry);
  REQUIRE_MESSAGE(dry->status == 200, dry->body);
  json p = json::parse(dry->body);
  CHECK(p["ok"] == true);
  CHECK(p["errors"].empty());
  CHECK(p["stations"]["added"] == json::array({"Radio Jeden", "Radio Dwa"}));
  CHECK(p["stations"]["changed"].empty());
  CHECK(p["stations"]["removed"].empty());
  CHECK(p["streams_disabled"].empty());
  CHECK(b.file()["stations"].empty());  // a dry run writes nothing
  CHECK(b.get("/api/config")["stations"].empty());

  auto done = b.client->Post("/api/config/import", b.auth, exported.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  p = json::parse(done->body);
  CHECK(p["ok"] == true);
  CHECK(p["stations"]["added"].size() == 2);
  CHECK(p.contains("backup"));

  const json now = b.file();
  REQUIRE(now["stations"].size() == 2);
  for (size_t i = 0; i < 2; ++i) {
    json want = exported["stations"][i];
    json got = now["stations"][i];
    CHECK(got == want);
  }
  CHECK(now["password_hash"] == hash_before);
  // the import went to the engine, too
  CHECK(b.get("/api/config")["stations"].size() == 2);
  CHECK(b.engine.config().stations.size() == 2);
  // the panel password is unchanged: the old password still logs in
  CHECK(b.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json")->status == 200);

  // a second import of the same file changes nothing
  done = b.client->Post("/api/config/import?dry_run=1", b.auth, exported.dump(), "application/json");
  REQUIRE(done);
  p = json::parse(done->body);
  CHECK(p["stations"]["added"].empty());
  CHECK(p["stations"]["changed"].empty());
  CHECK(p["stations"]["removed"].empty());
}

namespace {
// A disabled station with two AES inputs, the first one processed (1.6).
json two_input_station(const std::string& name, bool first, bool second) {
  json st = station_json(name, false, "haslo-strumienia", "/dwa-wejscia.mp3");
  st["inputs"] = json::array({{{"enabled", true},
                               {"name", "Studio A"},
                               {"sdp", loopback_sdp("Studio A", "239.69.230.11", 15230)},
                               {"latency_us", 20000},
                               {"processing", first}},
                              {{"enabled", true},
                               {"name", "Studio B"},
                               {"sdp", loopback_sdp("Studio B", "239.69.230.12", 15230)},
                               {"latency_us", 20000},
                               {"processing", second}}});
  return st;
}
}  // namespace

TEST_CASE("encoder HTTP: the processing flag of an input is saved, read back and derives sources.aes67") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", two_input_station("Dwa wejścia", true, false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];

  json cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == false);
  CHECK(cfg["stations"][0]["processing"]["sources"]["aes67"] == true);  // any input processed
  json file = f.file();
  CHECK(file["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(file["stations"][0]["inputs"][1]["processing"] == false);
  CHECK(file["stations"][0]["processing"]["sources"]["aes67"] == true);
  CHECK(f.engine.config().stations[0].inputs[0].processing);
  CHECK_FALSE(f.engine.config().stations[0].inputs[1].processing);

  // move the flag to the other input
  json edit = cfg["stations"][0];
  edit["inputs"][0]["processing"] = false;
  edit["inputs"][1]["processing"] = true;
  r = f.put("/api/stations/" + id, edit);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == true);
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == true);

  // none: sources.aes67 follows, although the client still sends the old value
  edit["inputs"][1]["processing"] = false;
  edit["processing"] = {{"sources", {{"aes67", true}}}};
  r = f.put("/api/stations/" + id, edit);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["stations"][0]["inputs"][1]["processing"] == false);
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == false);

  // a wrong type is refused with the field path, nothing changes
  edit["inputs"][1]["processing"] = "tak";
  r = f.put("/api/stations/" + id, edit);
  CHECK(r->status == 400);
  CHECK_MESSAGE(r->body.find("inputs[1].processing") != std::string::npos, r->body);
  CHECK(f.file()["stations"][0]["inputs"][1]["processing"] == false);

  // an old client that sends no per-input key and "sources.aes67": true processes every input
  json old = two_input_station("Stary klient", false, false);
  for (json& in : old["inputs"]) in.erase("processing");
  old["processing"] = {{"enabled", false}, {"sources", {{"aes67", true}, {"icecast", false}}}};
  r = f.post("/api/stations", old);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  CHECK(cfg["stations"][1]["inputs"][0]["processing"] == true);
  CHECK(cfg["stations"][1]["inputs"][1]["processing"] == true);
}

TEST_CASE("encoder HTTP: a save without the per-input processing keys keeps the stored flags, a file load still migrates") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", two_input_station("Stara karta", true, false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];

  // a panel tab from before the update (or a 1.5 client): no per-input key, sources.aes67 = true
  json stale = two_input_station("Stara karta po zmianie", false, false);
  for (json& in : stale["inputs"]) in.erase("processing");
  stale["processing"] = {{"enabled", false}, {"sources", {{"aes67", true}, {"icecast", false}}}};
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["name"] == "Stara karta po zmianie");  // the rest of the save went through
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == false);  // not migrated to "every input"
  CHECK(f.file()["stations"][0]["inputs"][1]["processing"] == false);
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == true);  // derived: one input is processed

  // the whole configuration saved the same way
  stale["id"] = id;
  stale["name"] = "Stara karta, cała konfiguracja";
  r = f.put("/api/config", json{{"stations", json::array({stale})}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["name"] == "Stara karta, cała konfiguracja");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == false);

  // a save that sends the keys is taken as it is
  json keyed = two_input_station("Z kluczami", false, true);
  r = f.put("/api/stations/" + id, keyed);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == true);

  // the file load migrates: the same body as a 1.5 file processes every input
  std::string err;
  auto loaded = be::config_from_json(json{{"version", 1}, {"stations", json::array({stale})}}.dump(), &err);
  REQUIRE_MESSAGE(loaded, err);
  CHECK(loaded->stations[0].inputs[0].processing);
  CHECK(loaded->stations[0].inputs[1].processing);
}

namespace {
// A stale client's station (no per-input "processing" key, the old sources.aes67) built from a two-input station.
json stale_client_station(const std::string& name, bool aes67) {
  json st = two_input_station(name, false, false);
  for (json& in : st["inputs"]) in.erase("processing");
  st["processing"] = {{"enabled", false}, {"sources", {{"aes67", aes67}, {"icecast", false}}}};
  return st;
}
json third_input() {
  return {{"enabled", true}, {"name", "Studio C"}, {"sdp", loopback_sdp("Studio C", "239.69.230.13", 15230)}, {"latency_us", 20000}};
}
}  // namespace

TEST_CASE("encoder HTTP: a save without the per-input keys: stored flags all equal, the client's sources.aes67 goes to every input (an added input follows all)") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", two_input_station("Wszystkie", true, true));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];
  // the old client adds a third input to an all-processed station and still says "AES67 processed"
  json stale = stale_client_station("Wszystkie", true);
  stale["inputs"].push_back(third_input());
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json cfg = f.get("/api/config");
  REQUIRE(cfg["stations"][0]["inputs"].size() == 3);
  for (int i = 0; i < 3; ++i) CHECK_MESSAGE(cfg["stations"][0]["inputs"][i]["processing"] == true, "input " << i);
  // the old client switches the AES67 inputs off: it takes effect, every input
  stale = stale_client_station("Wszystkie", false);
  stale["inputs"].push_back(third_input());
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  for (int i = 0; i < 3; ++i) CHECK_MESSAGE(cfg["stations"][0]["inputs"][i]["processing"] == false, "input " << i);
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == false);
  // and on again (all stored flags are equal: false)
  stale = stale_client_station("Wszystkie", true);
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == true);
}

TEST_CASE("encoder HTTP: a save without the per-input keys: mixed stored flags, the switch changed, every input gets the client's value") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", two_input_station("Mieszana", true, false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];
  // the stored derived value is true; the old client says false (it switched the AES67 inputs off)
  r = f.put("/api/stations/" + id, stale_client_station("Mieszana", false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json cfg = f.get("/api/config");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == false);
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == false);
}

TEST_CASE("encoder HTTP: a save without the per-input keys: mixed stored flags, the switch unchanged, the flags follow the inputs' SDP") {
  Fixture f;
  f.setup_and_login();
  auto r = f.post("/api/stations", two_input_station("Mieszana SDP", true, false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const std::string id = json::parse(r->body)["id"];
  // a stale client deletes the first (processed) input: the other keeps its own flag (false), nothing shifts
  json stale = stale_client_station("Mieszana SDP", true);
  stale["inputs"].erase(stale["inputs"].begin());
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json cfg = f.get("/api/config");
  REQUIRE(cfg["stations"][0]["inputs"].size() == 1);
  CHECK(cfg["stations"][0]["inputs"][0]["name"] == "Studio B");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == false);
  // a fresh mixed station: Studio A processed, Studio B not; the stale client reorders and adds an input
  r = f.put("/api/stations/" + id, two_input_station("Mieszana SDP", true, false));
  REQUIRE_MESSAGE(r->status == 200, r->body);
  stale = stale_client_station("Mieszana SDP", true);
  std::swap(stale["inputs"][0], stale["inputs"][1]);  // B, A
  stale["inputs"].push_back(third_input());           // B, A, C (no match in the stored station)
  r = f.put("/api/stations/" + id, stale);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  cfg = f.get("/api/config");
  REQUIRE(cfg["stations"][0]["inputs"].size() == 3);
  CHECK(cfg["stations"][0]["inputs"][0]["name"] == "Studio B");
  CHECK(cfg["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(cfg["stations"][0]["inputs"][1]["name"] == "Studio A");
  CHECK(cfg["stations"][0]["inputs"][1]["processing"] == true);  // follows its SDP, not its position
  CHECK(cfg["stations"][0]["inputs"][2]["name"] == "Studio C");
  CHECK(cfg["stations"][0]["inputs"][2]["processing"] == false);  // unmatched: not processed
  CHECK(f.file()["stations"][0]["processing"]["sources"]["aes67"] == true);
}

TEST_CASE("encoder HTTP: the status lists processed_inputs in the processing object") {
  Fixture f;
  f.setup_and_login();
  json st = two_input_station("Radio Status", true, false);
  st["enabled"] = true;
  auto r = f.post("/api/stations", st);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json p;
  REQUIRE(wait_for(
      [&] {
        const json s = f.get("/api/status");
        if (s["stations"].size() != 1 || s["stations"][0]["running"] != true) return false;
        p = s["stations"][0]["processing"];
        return true;
      },
      10000));
  REQUIRE(p.contains("processed_inputs"));
  CHECK(p["processed_inputs"].is_array());  // the engine fills it in; without processing it is empty
  CHECK(p["processed_inputs"].empty());
}

TEST_CASE("encoder HTTP: the status lists the processed inputs of a station with Stereo Tool running") {
  fake_st::UseFake use;
  StFolder dir("pinputs");
  Fixture f(dir.path);
  f.setup_and_login();
  REQUIRE(f.post("/api/stereotool/presets", upload_body("Start.sts", fake_sts(0.5, 128)))->status == 200);
  json cfg = f.get("/api/config");
  cfg["stations"] = json::array({processing_station("Radio Przetwarza", true, "Start.sts", kStationKey)});
  auto r = f.put("/api/config", cfg);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  REQUIRE(wait_for([&] { return f.get("/api/status")["stations"][0]["processing"]["state"] == "running"; }, 10000));
  const json p = f.get("/api/status")["stations"][0]["processing"];
  REQUIRE(p.contains("processed_inputs"));
  REQUIRE(p["processed_inputs"].is_array());
  CHECK_FALSE(p["processed_inputs"].empty());
  CHECK(p["processed_inputs"][0] == "Wejscie");
}

TEST_CASE("encoder HTTP: export and import carry the processing flag of an input, and a change shows in the preview") {
  json exported;
  {
    Fixture a;
    a.setup_and_login();
    REQUIRE(a.post("/api/stations", two_input_station("Radio Jeden", false, true))->status == 200);
    exported = json::parse(a.client->Get("/api/config/export", a.auth)->body);
  }
  REQUIRE(exported["stations"].size() == 1);
  CHECK(exported["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(exported["stations"][0]["inputs"][1]["processing"] == true);
  CHECK(exported["stations"][0]["processing"]["sources"]["aes67"] == true);

  Fixture b;
  b.setup_and_login();
  auto done = b.client->Post("/api/config/import", b.auth, exported.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  CHECK(b.file()["stations"][0]["inputs"][0]["processing"] == false);
  CHECK(b.file()["stations"][0]["inputs"][1]["processing"] == true);
  CHECK_FALSE(b.engine.config().stations[0].inputs[0].processing);
  CHECK(b.engine.config().stations[0].inputs[1].processing);

  // a file that differs only in one input's flag: that station is listed as changed
  json file = exported;
  file["stations"][0]["inputs"][0]["processing"] = true;
  auto dry = b.client->Post("/api/config/import?dry_run=1", b.auth, file.dump(), "application/json");
  REQUIRE(dry);
  REQUIRE_MESSAGE(dry->status == 200, dry->body);
  json p = json::parse(dry->body);
  CHECK(p["ok"] == true);
  CHECK(p["stations"]["added"].empty());
  CHECK(p["stations"]["removed"].empty());
  CHECK(p["stations"]["changed"] == json::array({"Radio Jeden"}));

  // a 1.5 export (no per-input key, sources.aes67 on) imports with every AES input processed
  json old = exported;
  for (json& in : old["stations"][0]["inputs"]) in.erase("processing");
  old["stations"][0]["processing"]["sources"]["aes67"] = true;
  auto imported = b.client->Post("/api/config/import", b.auth, old.dump(), "application/json");
  REQUIRE(imported);
  REQUIRE_MESSAGE(imported->status == 200, imported->body);
  CHECK(b.file()["stations"][0]["inputs"][0]["processing"] == true);
  CHECK(b.file()["stations"][0]["inputs"][1]["processing"] == true);
}

TEST_CASE("encoder HTTP: import preview lists added, changed and removed stations and the settings it changes") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", station_json("Zostaje", false, "p1", "/a.mp3"))->status == 200);
  REQUIRE(f.post("/api/stations", station_json("Zmieniona", false, "p2", "/b.mp3"))->status == 200);
  REQUIRE(f.post("/api/stations", station_json("Znika", false, "p3", "/c.mp3"))->status == 200);
  json file = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  file["stations"].erase(2);
  file["stations"][1]["name"] = "Zmieniona nazwa";
  file["stations"].push_back(station_json("Nowa", false, "p4", "/d.mp3"));
  file["http_port"] = 8123;
  file["ptp_domain"] = 5;

  auto r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json p = json::parse(r->body);
  CHECK(p["ok"] == true);
  CHECK(p["stations"]["added"] == json::array({"Nowa"}));
  CHECK(p["stations"]["changed"] == json::array({"Zmieniona nazwa"}));
  CHECK(p["stations"]["removed"] == json::array({"Znika"}));
  CHECK(p["settings_changed"] == json::array({"ptp_domain", "http_port"}));
  CHECK(f.engine.config().stations.size() == 3);
}

TEST_CASE("encoder HTTP: PTP role and priorities are saved, validated, shown in the status, exported and never changed by import") {
  Fixture f;
  f.setup_and_login();
  // defaults: slave 250/128, not the master
  json cfg = f.get("/api/config");
  CHECK(cfg["ptp_role"] == "slave");
  CHECK(cfg["ptp_priority1"] == 250);
  CHECK(cfg["ptp_priority2"] == 128);
  json s = f.get("/api/status");
  CHECK(s["ptp"]["role"] == "slave");
  CHECK(s["ptp"]["priority1"] == 250);
  CHECK(s["ptp"]["priority2"] == 128);
  CHECK(s["ptp"]["master_self"] == false);

  auto r = f.put("/api/config", {{"ptp_role", "preferred"}, {"ptp_priority1", 100}, {"ptp_priority2", 7}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["ptp_role"] == "preferred");
  CHECK(f.file()["ptp_priority1"] == 100);
  CHECK(f.file()["ptp_priority2"] == 7);
  CHECK(f.engine.config().ptp_role == bam::PtpRole::Preferred);
  s = f.get("/api/status");
  CHECK(s["ptp"]["role"] == "preferred");
  CHECK(s["ptp"]["priority1"] == 100);
  CHECK(s["ptp"]["priority2"] == 7);

  // refused with nothing changed
  r = f.put("/api/config", {{"ptp_role", "szef"}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["error"].get<std::string>().find("ptp_role") != std::string::npos);
  r = f.put("/api/config", {{"ptp_priority1", 256}});
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["issues"][0]["field"] == "ptp_priority1");
  r = f.put("/api/config", {{"ptp_priority2", -1}});
  CHECK(r->status == 400);
  CHECK(f.file()["ptp_role"] == "preferred");
  CHECK(f.file()["ptp_priority1"] == 100);

  // export carries them; the import never changes them (ruling 1.5-R5): this computer keeps its
  // role and priorities, and the preview and the result warn when the file's values differ
  json file = json::parse(f.client->Get("/api/config/export", f.auth)->body);
  CHECK(file["ptp_role"] == "preferred");
  CHECK(file["ptp_priority1"] == 100);
  auto has_ptp_warning = [](const json& body) {
    for (const json& w : body["warnings"])
      if (w["field"] == "ptp_role") return w["message"].get<std::string>();
    return std::string();
  };
  // the same values as here: no warning, nothing listed
  auto p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  REQUIRE_MESSAGE(p->status == 200, p->body);
  CHECK(has_ptp_warning(json::parse(p->body)).empty());
  CHECK(json::parse(p->body)["settings_changed"] == json::array());

  // a file from a computer with other values
  file["ptp_role"] = "auto";
  file["ptp_priority1"] = 90;
  file["ptp_priority2"] = 8;
  p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  REQUIRE_MESSAGE(p->status == 200, p->body);
  CHECK(json::parse(p->body)["settings_changed"] == json::array());
  const std::string dry_warning = has_ptp_warning(json::parse(p->body));
  CHECK(dry_warning ==
        "Rola i priorytety PTP z pliku („automatyczna”, 90/8) nie zostały przeniesione — ten komputer zostaje „preferowany master” 100/7. "
        "Zmień je w Ustawieniach, jeśli trzeba.");
  CHECK(f.engine.config().ptp_role == bam::PtpRole::Preferred);  // a dry run changes nothing
  auto done = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  CHECK(has_ptp_warning(json::parse(done->body)) == dry_warning);
  CHECK(f.engine.config().ptp_role == bam::PtpRole::Preferred);
  CHECK(f.engine.config().ptp_priority1 == 100);
  CHECK(f.engine.config().ptp_priority2 == 7);
  CHECK(f.file()["ptp_role"] == "preferred");

  // the dangerous direction: a "slave" computer imports a file made by a master
  CHECK(f.put("/api/config", {{"ptp_role", "slave"}, {"ptp_priority1", 250}, {"ptp_priority2", 128}})->status == 200);
  file["ptp_role"] = "preferred";
  file["ptp_priority1"] = 100;
  file["ptp_priority2"] = 128;
  done = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  CHECK(f.engine.config().ptp_role == bam::PtpRole::Slave);
  CHECK(f.engine.config().ptp_priority1 == 250);
  CHECK(f.engine.config().ptp_priority2 == 128);
  CHECK(f.file()["ptp_role"] == "slave");
  CHECK(has_ptp_warning(json::parse(done->body)) ==
        "Rola i priorytety PTP z pliku („preferowany master”, 100/128) nie zostały przeniesione — ten komputer zostaje „tylko slave” 250/128. "
        "Zmień je w Ustawieniach, jeśli trzeba.");

  // priorities in the file that are out of range cannot refuse the import: they are not imported
  file["ptp_priority1"] = 999;
  p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  CHECK_MESSAGE(p->status == 200, p->body);

  // an unknown role in an imported file stays a hard error (only the service start is lenient)
  file["ptp_role"] = "master";
  p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  CHECK(p->status == 400);
  CHECK(json::parse(p->body)["errors"][0]["message"].get<std::string>().find("ptp_role") != std::string::npos);
  file["ptp_role"] = "preferred";

  // a file from an older version (no PTP keys) changes nothing and warns of nothing
  file.erase("ptp_role");
  file.erase("ptp_priority1");
  file.erase("ptp_priority2");
  p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  CHECK(json::parse(p->body)["settings_changed"] == json::array());
  CHECK(has_ptp_warning(json::parse(p->body)).empty());
}

TEST_CASE("encoder HTTP: the Icecast network card: saved when it is on this computer, refused otherwise") {
  Fixture f;
  f.setup_and_login();
  CHECK(f.get("/api/config")["icecast_interface_ip"] == "");
  CHECK(f.file()["icecast_interface_ip"] == "");

  // an address that no card here has (TEST-NET-1): refused in Polish, nothing changes
  auto r = f.put("/api/config", {{"icecast_interface_ip", "192.0.2.1"}});
  REQUIRE(r);
  CHECK(r->status == 400);
  json body = json::parse(r->body);
  CHECK(body["ok"] == false);
  REQUIRE(body["issues"].size() == 1);
  CHECK(body["issues"][0]["field"] == "icecast_interface_ip");
  CHECK(body["issues"][0]["message"].get<std::string>().find("192.0.2.1") != std::string::npos);
  CHECK(body["issues"][0]["message"].get<std::string>().find("nie ma na tym komputerze") != std::string::npos);
  CHECK(f.file()["icecast_interface_ip"] == "");
  CHECK(f.engine.config().icecast_interface_ip.empty());

  // not an IPv4 address: refused by the configuration's own validation
  r = f.put("/api/config", {{"icecast_interface_ip", "eth0"}});
  REQUIRE(r);
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["issues"][0]["field"] == "icecast_interface_ip");

  // an address of this computer: saved, applied, and back to automatic
  r = f.put("/api/config", {{"icecast_interface_ip", kLoopback}});
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["icecast_interface_ip"] == kLoopback);
  CHECK(f.get("/api/config")["icecast_interface_ip"] == kLoopback);
  CHECK(f.engine.config().icecast_interface_ip == kLoopback);
  // it is in the export, too
  CHECK(f.get("/api/config/export")["icecast_interface_ip"] == kLoopback);
  r = f.put("/api/config", {{"icecast_interface_ip", ""}});
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(f.engine.config().icecast_interface_ip.empty());
}

TEST_CASE("encoder HTTP: an import carries the Icecast network card; one that is not on this computer comes in as automatic") {
  Fixture f;
  f.setup_and_login();
  json file = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  CHECK(file.contains("icecast_interface_ip"));

  file["icecast_interface_ip"] = kLoopback;
  auto r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json p = json::parse(r->body);
  CHECK(p["ok"] == true);
  CHECK(p["settings_changed"] == json::array({"icecast_interface_ip"}));
  CHECK(p["warnings"].empty());
  CHECK(f.engine.config().icecast_interface_ip.empty());  // a dry run changes nothing
  r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK(f.engine.config().icecast_interface_ip == kLoopback);

  // another computer's card: no refusal, a warning, and the setting stays as it was here
  file["icecast_interface_ip"] = "192.0.2.1";
  r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  p = json::parse(r->body);
  CHECK(p["ok"] == true);
  REQUIRE(p["warnings"].size() == 1);
  CHECK(p["warnings"][0]["field"] == "icecast_interface_ip");
  CHECK(p["warnings"][0]["message"].get<std::string>().find("192.0.2.1") != std::string::npos);
  CHECK(p["settings_changed"] == json::array({"icecast_interface_ip"}));  // 127.0.0.1 -> automatic
  r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(f.engine.config().icecast_interface_ip.empty());

  // a malformed address is a plain error
  file["icecast_interface_ip"] = "10.0.0";
  r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  p = json::parse(r->body);
  CHECK(p["ok"] == false);
  CHECK(p["errors"][0]["field"] == "icecast_interface_ip");
}

TEST_CASE("encoder HTTP: a dry run writes nothing; a real import keeps a backup with the old content") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", station_json("Stara", false, "haslo-strumienia"))->status == 200);
  const std::string before = read_file(f.config_path);
  json file = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  file["stations"][0]["name"] = "Nowa nazwa";

  auto dry = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(dry);
  CHECK(dry->status == 200);
  CHECK(read_file(f.config_path) == before);
  CHECK_FALSE(json::parse(dry->body).contains("backup"));
  CHECK(f.engine.config().stations[0].name == "Stara");

  auto real = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(real);
  REQUIRE_MESSAGE(real->status == 200, real->body);
  const std::string backup = json::parse(real->body)["backup"];
  CHECK(std::regex_match(backup, std::regex(R"(.+\.json\.bak-\d{8}-\d{6}(-\d+)?)")));
  const std::filesystem::path dir = std::filesystem::path(f.config_path).parent_path().empty() ? std::filesystem::path(".") : std::filesystem::path(f.config_path).parent_path();
  const std::string backup_path = (dir / backup).string();
  CHECK(read_file(backup_path) == before);
  CHECK(read_file(f.config_path) != before);
  CHECK(f.file()["stations"][0]["name"] == "Nowa nazwa");
  CHECK(f.engine.config().stations[0].name == "Nowa nazwa");

  // a second import in the same second does not overwrite the first backup
  auto again = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(again);
  const std::string backup2 = json::parse(again->body)["backup"];
  CHECK(backup2 != backup);
  CHECK(read_file(backup_path) == before);
  std::remove(backup_path.c_str());
  std::remove((dir / backup2).string().c_str());
}

TEST_CASE("encoder HTTP: a file from 1.2 (no source, no Icecast input) imports with the defaults") {
  Fixture f;
  f.setup_and_login();
  json file = {{"version", 1},
               {"http_port", 8070},
               {"stations", json::array({station_json("Stara stacja", false, "haslo-strumienia")})}};
  file["stations"][0]["processing"] = {{"enabled", false}, {"preset", ""}, {"license_key", ""}};
  auto r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json st = f.file()["stations"][0];
  CHECK(st["source"]["primary"] == "aes67");
  CHECK(st["source"]["failover"] == false);
  CHECK(st["source"]["silence_dbfs"] == -50);
  CHECK(st["source"]["silence_s"] == 10);
  CHECK(st["source"]["return_s"] == 10);
  CHECK(st["icecast_input"]["enabled"] == false);
  CHECK(st["icecast_input"]["url"] == "");
  CHECK(st["processing"]["sources"]["aes67"] == false);
  CHECK(st["processing"]["sources"]["icecast"] == false);
  CHECK(st["streams"][0]["password"] == "haslo-strumienia");
}

TEST_CASE("encoder HTTP: an invalid import file gives errors and changes nothing") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", station_json("Stara", false, "haslo-strumienia"))->status == 200);
  const std::string before = read_file(f.config_path);
  const std::filesystem::path dir = std::filesystem::path(f.config_path).parent_path().empty() ? std::filesystem::path(".") : std::filesystem::path(f.config_path).parent_path();

  auto count_backups = [&] {
    int n = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir))
      if (e.path().filename().string().rfind(std::filesystem::path(f.config_path).filename().string() + ".bak-", 0) == 0) ++n;
    return n;
  };
  const int backups = count_backups();

  json bad = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  bad["stations"][0]["icecast_input"] = {{"enabled", true}, {"url", "https://127.0.0.1:1/x.mp3"}};  // HTTPS is not supported
  for (const char* path : {"/api/config/import?dry_run=1", "/api/config/import"}) {
    auto r = f.client->Post(path, f.auth, bad.dump(), "application/json");
    REQUIRE_MESSAGE(r, path);
    CHECK_MESSAGE(r->status == 400, path << ": " << r->body);
    const json p = json::parse(r->body);
    CHECK(p["ok"] == false);
    REQUIRE(p["errors"].size() >= 1);
    CHECK(p["errors"][0]["field"].get<std::string>().find("icecast_input") != std::string::npos);
    CHECK(p["errors"][0]["message"].get<std::string>().find("HTTPS") != std::string::npos);
    CHECK_FALSE(p.contains("backup"));
  }
  // a file that is not a configuration
  for (const std::string& text : {std::string("{\"version\": 1, \"stations\": 5}"), std::string("{\"version\": 99}"), std::string("[1,2]"), std::string("to nie json")}) {
    auto r = f.client->Post("/api/config/import", f.auth, text, "application/json");
    REQUIRE(r);
    CHECK_MESSAGE(r->status == 400, text << " -> " << r->body);
    const json answer = json::parse(r->body);
    CHECK((answer.contains("error") || answer.contains("errors")));
  }
  auto r = f.client->Post("/api/config/import?dry_run=yes", f.auth, "{}", "application/json");
  REQUIRE(r);
  CHECK(r->status == 400);  // a typo never turns a dry run into a real import

  CHECK(read_file(f.config_path) == before);
  CHECK(f.engine.config().stations.size() == 1);
  CHECK(count_backups() == backups);
}

TEST_CASE("encoder HTTP: an import without stream passwords disables those streams; matching ones keep the stored password") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", station_json("Znana", true, "stare-haslo", "/znana.mp3"))->status == 200);
  const std::string known_id = f.file()["stations"][0]["id"];

  json file = json::parse(f.client->Get("/api/config/export?secrets=0", f.auth)->body);
  // station 1 matches by id, stream id and server: its password comes back
  CHECK(file["stations"][0]["streams"][0]["password"] == "");
  // a second station of the file is new: its enabled stream has no password anywhere
  file["stations"].push_back(station_json("Nowa bez hasła", true, "", "/nowa.mp3"));

  auto dry = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(dry);
  REQUIRE_MESSAGE(dry->status == 200, dry->body);
  json p = json::parse(dry->body);
  CHECK(p["ok"] == true);
  REQUIRE(p["streams_disabled"].size() == 1);
  CHECK(p["streams_disabled"][0]["station"] == "Nowa bez hasła");
  CHECK(p["streams_disabled"][0]["mount"] == "/nowa.mp3");
  CHECK(p["stations"]["added"] == json::array({"Nowa bez hasła"}));
  CHECK(p["stations"]["changed"].empty());

  auto real = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(real);
  REQUIRE_MESSAGE(real->status == 200, real->body);
  const json now = f.file();
  CHECK(now["stations"][0]["id"] == known_id);
  CHECK(now["stations"][0]["streams"][0]["password"] == "stare-haslo");
  CHECK(now["stations"][0]["streams"][0]["enabled"] == true);
  CHECK(now["stations"][1]["streams"][0]["enabled"] == false);
  CHECK(now["stations"][1]["streams"][0]["password"] == "");

  // a stream that moved to another server does not get the stored password
  file["stations"][0]["streams"][0]["host"] = "127.0.0.2";
  p = json::parse(f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json")->body);
  CHECK(p["ok"] == true);
  CHECK(p["streams_disabled"].size() == 2);
}

TEST_CASE("encoder HTTP: an import keeps the Icecast input password of the same server and processing without a key goes off") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", icecast_station_json("Radio", false, "haslo-wejscia"))->status == 200);
  json file = json::parse(f.client->Get("/api/config/export?secrets=0", f.auth)->body);
  CHECK(file["stations"][0]["icecast_input"]["password"] == "");
  file["stations"][0]["processing"] = {{"enabled", true}, {"sources", {{"aes67", true}, {"icecast", false}}}, {"preset", "FM.sts"}, {"license_key", ""}};

  auto r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json p = json::parse(r->body);
  REQUIRE(p["warnings"].size() == 1);
  CHECK(p["warnings"][0]["field"] == "stations[0].processing.enabled");
  const json st = f.file()["stations"][0];
  CHECK(st["icecast_input"]["password"] == "haslo-wejscia");
  CHECK(st["processing"]["enabled"] == false);
  CHECK(st["processing"]["preset"] == "FM.sts");
}

TEST_CASE("encoder HTTP: an import judges the licence key after the trim") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", icecast_station_json("Radio", false, "haslo-wejscia"))->status == 200);
  json file = json::parse(f.client->Get("/api/config/export?secrets=0", f.auth)->body);
  // a key of blanks is no key: the processing comes in off instead of the whole import being refused
  file["stations"][0]["processing"] = {{"enabled", true}, {"sources", {{"aes67", true}, {"icecast", false}}}, {"preset", "FM.sts"}, {"license_key", "   "}};
  auto r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json p = json::parse(r->body);
  REQUIRE(p["warnings"].size() == 1);
  CHECK(p["warnings"][0]["field"] == "stations[0].processing.enabled");
  CHECK(f.file()["stations"][0]["processing"]["enabled"] == false);

  // the same with no source selected: the configuration still needs its key (validate_config), so it comes in off too
  file["stations"][0]["processing"] = {{"enabled", true}, {"sources", {{"aes67", false}, {"icecast", false}}}, {"preset", "FM.sts"}, {"license_key", ""}};
  r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  p = json::parse(r->body);
  CHECK(p["warnings"].size() == 1);
  CHECK(f.file()["stations"][0]["processing"]["enabled"] == false);
}

TEST_CASE("encoder HTTP: an import never changes the panel password, whatever the file says") {
  Fixture f;
  f.setup_and_login();
  const std::string hash = f.file()["password_hash"];
  json file = {{"version", 1},
               {"password_hash", bam::make_password_hash("wlasnehaslo99")},
               {"next_station_number", 9999},
               {"export", {{"version", "1.5.0"}, {"computer", "INNY"}}},
               {"stations", json::array()}};
  auto r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["password_hash"] == hash);
  CHECK(f.file()["next_station_number"] == 1);
  CHECK(f.client->Post("/api/login", json{{"password", kPassword}}.dump(), "application/json")->status == 200);
  CHECK(f.client->Post("/api/login", json{{"password", "wlasnehaslo99"}}.dump(), "application/json")->status == 401);
}

TEST_CASE("encoder HTTP: an import body over 1 MB is refused; import errors name no password") {
  Fixture f;
  f.setup_and_login();
  const uint16_t port = f.server->port();
  // refused on its headers, with or without a session, before the body is read
  for (const std::string& cookie : {f.cookie(), std::string()})
    for (const char* path : {"/api/config/import", "/api/config/import?dry_run=1"}) {
      CAPTURE(path);
      CHECK(status_or_reset(raw_status(port, head_with_length("POST", path, "application/json", 2'000'000, cookie)), 413));
    }
  CHECK(f.engine.config().stations.empty());

  // a rejected file never echoes a password back
  json bad = {{"version", 1}, {"stations", json::array({icecast_station_json("Radio", true, "haslo-wejscia")})}};
  bad["stations"][0]["icecast_input"]["url"] = "https://127.0.0.1/x.mp3";
  auto r = f.client->Post("/api/config/import", f.auth, bad.dump(), "application/json");
  REQUIRE(r);
  CHECK(r->status == 400);
  check_no_secrets(r->body, "import errors");
}

TEST_CASE("encoder HTTP: a preset that is not uploaded blocks processing only when a source is selected") {
  Fixture f;
  f.setup_and_login();
  json st = station_json("Radio", true, "haslo-strumienia");
  st["processing"] = {{"enabled", true}, {"preset", "Brak.sts"}, {"license_key", "<klucz-stereo-tool>"}, {"sources", {{"aes67", false}, {"icecast", false}}}};
  auto r = f.post("/api/stations", st);
  REQUIRE_MESSAGE(r->status == 200, r->body);  // processing is configured but runs on no source: no preset needed yet
  const std::string id = json::parse(r->body)["id"];
  CHECK(f.get("/api/stereotool")["stations"][0]["processing_runs"] == false);

  st["processing"]["sources"]["aes67"] = true;
  st["inputs"][0]["processing"] = true;  // 1.6: the inputs decide; a save without the key keeps the stored flag (ruling 1.6-R6)
  r = f.put("/api/stations/" + id, st);
  CHECK(r->status == 400);
  CHECK(json::parse(r->body)["issues"][0]["field"] == "stations[0].processing.preset");
}

TEST_CASE("encoder HTTP: a preset missing on this computer comes in with processing switched off (import), PUT still refuses it") {
  Fixture f;  // no presets folder: nothing is uploaded
  f.setup_and_login();
  json st = station_json("Radio", true, "haslo-strumienia");
  st["processing"] = {{"enabled", true}, {"preset", "Brak.sts"}, {"license_key", "<klucz-stereo-tool>"}, {"sources", {{"aes67", true}, {"icecast", false}}}};
  CHECK(f.post("/api/stations", st)->status == 400);  // PUT/POST: refused as before
  const json file = {{"version", 1}, {"stations", json::array({st})}};

  const std::string expected = "Stacja „Radio”: brak presetu „Brak.sts” na tym komputerze — wgraj go i włącz processing";
  for (const char* path : {"/api/config/import?dry_run=1", "/api/config/import"}) {
    auto r = f.client->Post(path, f.auth, file.dump(), "application/json");
    REQUIRE_MESSAGE(r, path);
    REQUIRE_MESSAGE(r->status == 200, path << ": " << r->body);
    const json p = json::parse(r->body);
    CHECK(p["ok"] == true);
    CHECK(p["errors"].empty());
    REQUIRE_MESSAGE(p["warnings"].size() == 1, path);
    CHECK(p["warnings"][0]["message"] == expected);
    CHECK(p["warnings"][0]["field"] == "stations[0].processing.preset");
  }
  const json stored = f.file()["stations"][0]["processing"];
  CHECK(stored["enabled"] == false);
  CHECK(stored["preset"] == "Brak.sts");
  CHECK(stored["license_key"] == "<klucz-stereo-tool>");
  CHECK(stored["sources"]["aes67"] == true);
}

TEST_CASE("encoder HTTP: a file that is not a configuration is refused") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.post("/api/stations", station_json("Stara", false, "haslo-strumienia"))->status == 200);
  const std::string before = read_file(f.config_path);
  for (const char* text : {"{}", "{\"foo\":1}", "{\"version\":1}", "{\"stations\":\"x\"}", "{\"stations\":{}}"}) {
    for (const char* path : {"/api/config/import?dry_run=1", "/api/config/import"}) {
      auto r = f.client->Post(path, f.auth, text, "application/json");
      REQUIRE_MESSAGE(r, text);
      CHECK_MESSAGE(r->status == 400, path << " " << text << ": " << r->body);
      const json p = json::parse(r->body);
      CHECK(p["ok"] == false);
      REQUIRE(p["errors"].size() == 1);
      CHECK(p["errors"][0]["message"].get<std::string>().find("to nie jest plik konfiguracji") == 0);
    }
  }
  CHECK(read_file(f.config_path) == before);
  CHECK(f.engine.config().stations.size() == 1);
}

TEST_CASE("encoder HTTP: import lists a disabled stream by the station name, or its id when it has no name; warns about an Icecast user without password") {
  Fixture f;
  f.setup_and_login();
  json named = station_json("Nazwana", true, "", "/a.mp3");
  json unnamed = station_json("", true, "", "/b.mp3");
  unnamed["inputs"][0]["sdp"] = loopback_sdp("Wejscie", "239.69.230.2", 15231);
  json ic = station_json("Z wejściem", true, "haslo", "/c.mp3");
  ic["inputs"][0]["sdp"] = loopback_sdp("Wejscie", "239.69.230.3", 15232);
  ic["icecast_input"] = {{"enabled", true}, {"url", "http://127.0.0.1:1/x.mp3"}, {"user", "uzytkownik"}, {"password", ""}};
  const json file = {{"version", 1}, {"stations", json::array({named, unnamed, ic})}};

  auto r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  const json p = json::parse(r->body);
  CHECK(p["ok"] == true);
  REQUIRE(p["streams_disabled"].size() == 2);
  CHECK(p["streams_disabled"][0]["station"] == "Nazwana");
  const std::string label = p["streams_disabled"][1]["station"];
  CHECK_FALSE(label.empty());
  CHECK(std::regex_match(label, std::regex("s[0-9]+")));
  CHECK(p["stations"]["added"][1] == label);  // the same label in every list
  REQUIRE(p["warnings"].size() == 1);
  CHECK(p["warnings"][0]["field"] == "stations[2].icecast_input.password");
  CHECK(p["warnings"][0]["message"] == "Stacja „Z wejściem”: wejście Icecast ma użytkownika, ale nie ma hasła — wpisz je po imporcie");

  r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");  // still succeeds
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(f.file()["stations"][2]["icecast_input"]["enabled"] == true);
}

TEST_CASE("encoder HTTP: an import with no configuration file path writes no backup anywhere") {
  be::EncoderEngine engine(http_engine_options(""));
  be::EncoderConfig cfg = be::default_encoder_config();
  cfg.interface_ip = kLoopback;
  cfg.http_bind = kLoopback;
  std::string err;
  REQUIRE_MESSAGE(engine.start(cfg, &err), err);
  be::EncoderHttpServer server(engine, "");
  REQUIRE_MESSAGE(server.start(kLoopback, 0, &err), err);
  httplib::Client client(kLoopback, server.port());
  client.set_read_timeout(10, 0);
  auto setup = client.Post("/api/setup", json{{"password", kPassword}}.dump(), "application/json");
  REQUIRE(setup);
  REQUIRE(setup->status == 200);
  const std::string cookie = setup->get_header_value("Set-Cookie");
  const httplib::Headers auth{{"Cookie", cookie.substr(0, cookie.find(';'))}};

  const json file = {{"version", 1}, {"stations", json::array({station_json("Radio", false, "haslo-strumienia")})}};
  auto r = client.Post("/api/config/import", auth, file.dump(), "application/json");
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["backup"] == "");
  for (const auto& e : std::filesystem::directory_iterator("."))
    CHECK_MESSAGE(e.path().filename().string().rfind(".bak-", 0) != 0, e.path().string());
  server.stop();
  engine.stop();
}

namespace {
// A server started the way the service starts it (start_panel) on a free port, with its own engine.
struct PanelRig {
  be::EncoderEngine engine{http_engine_options("")};
  be::EncoderHttpServer server{engine, ""};
  be::EncoderConfig cfg = be::default_encoder_config();

  PanelRig(bool follow_icecast, const std::string& bind, const std::string& card, uint16_t port = 0) {
    cfg.interface_ip = kLoopback;  // the engine's own card: loopback only
    cfg.http_bind_icecast = follow_icecast;
    cfg.http_bind = bind;
    cfg.icecast_interface_ip = card;
    cfg.http_port = port;
    be::sync_http_bind(cfg);
    std::string err;
    REQUIRE_MESSAGE(engine.start(cfg, &err), err);
    REQUIRE_MESSAGE(server.start_panel(cfg, &err), err);
  }
  ~PanelRig() {
    server.stop();
    engine.stop();
  }
  bool answers(const std::string& address) {
    httplib::Client client(address, server.port());
    client.set_connection_timeout(2, 0);
    client.set_read_timeout(5, 0);
    auto r = client.Get("/api/health");
    return r && r->status == 200;
  }
  json status() {
    httplib::Client client(kLoopback, server.port());
    client.set_read_timeout(10, 0);
    auto setup = client.Post("/api/setup", json{{"password", kPassword}}.dump(), "application/json");
    REQUIRE(setup);
    const std::string cookie = setup->get_header_value("Set-Cookie");
    auto r = client.Get("/api/status", httplib::Headers{{"Cookie", cookie.substr(0, cookie.find(';'))}});
    REQUIRE(r);
    REQUIRE(r->status == 200);
    return json::parse(r->body);
  }
};
}  // namespace

TEST_CASE("encoder HTTP: the panel on the Icecast card also answers on 127.0.0.1") {
  PanelRig rig(true, "127.0.0.1", kLoopback);  // the card is this computer's loopback
  CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
  CHECK(rig.server.waiting_address().empty());
  CHECK(rig.answers(kLoopback));
  const json s = rig.status();
  CHECK(s["panel"]["port"] == rig.server.port());
  CHECK(s["panel"]["addresses"] == json::array({kLoopback}));
  CHECK_FALSE(s["panel"].contains("waiting_for"));
}

TEST_CASE("encoder HTTP: the panel on the Icecast card while the card is automatic listens on 127.0.0.1 only") {
  PanelRig rig(true, "127.0.0.1", "");
  CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
  CHECK(rig.server.waiting_address().empty());  // nothing to wait for: no card is chosen
  CHECK_FALSE(rig.server.retry_waiting_address());
  CHECK(rig.answers(kLoopback));
  CHECK(rig.status()["panel"]["addresses"] == json::array({kLoopback}));
  bool logged = false;
  for (const bam::LogEntry& e : bam::Logger::instance().recent(200))
    logged |= e.level == bam::LogLevel::Warning && e.message.find("automatycznie") != std::string::npos &&
              e.message.find("127.0.0.1") != std::string::npos;
  CHECK(logged);
}

TEST_CASE("encoder HTTP: a panel card that is not on this computer leaves 127.0.0.1 up and is retried") {
  PanelRig rig(true, "192.0.2.1", "192.0.2.1");  // TEST-NET-1: no card here has it
  CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
  CHECK(rig.server.waiting_address() == "192.0.2.1");
  CHECK(rig.answers(kLoopback));
  CHECK_FALSE(rig.server.retry_waiting_address());  // still not there
  CHECK(rig.server.waiting_address() == "192.0.2.1");
  CHECK(rig.status()["panel"]["waiting_for"] == "192.0.2.1");
  bool logged = false;
  for (const bam::LogEntry& e : bam::Logger::instance().recent(200))
    logged |= e.level == bam::LogLevel::Warning && e.message.find("192.0.2.1") != std::string::npos &&
              e.message.find("ponawiam") != std::string::npos;
  CHECK(logged);
}

TEST_CASE("encoder HTTP: a panel listener that ended (its card went away) is bound again by the retry") {
  PanelRig rig(true, "127.0.0.1", kLoopback);
  REQUIRE(rig.answers(kLoopback));
  CHECK_FALSE(rig.server.retry_waiting_address());  // a healthy panel: nothing to do
  REQUIRE(rig.server.end_listener_for_test(kLoopback));
  CHECK_FALSE(rig.answers(kLoopback));  // dead: nothing listens
  CHECK(rig.server.retry_waiting_address());
  CHECK(rig.answers(kLoopback));
  CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
  CHECK(rig.server.waiting_address().empty());
  bool logged = false;
  for (const bam::LogEntry& e : bam::Logger::instance().recent(200))
    logged |= e.level == bam::LogLevel::Warning && e.message.find("nasłuch na 127.0.0.1 zakończył się") != std::string::npos;
  CHECK(logged);
}

TEST_CASE("encoder HTTP: 127.0.0.1 is the only listener of a configuration that names it") {
  PanelRig rig(false, "127.0.0.1", "10.1.2.3");
  CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
  CHECK(rig.answers(kLoopback));
}

#ifdef __linux__
// Only Linux has all of 127.0.0.0/8 on the loopback interface.
TEST_CASE("encoder HTTP: another address and 127.0.0.1 both answer; a busy address comes up when it is free") {
  {
    PanelRig rig(false, "127.0.0.2", "");  // a specific address: and 127.0.0.1
    CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback, "127.0.0.2"});
    CHECK(rig.answers(kLoopback));
    CHECK(rig.answers("127.0.0.2"));
  }
  {
    PanelRig rig(true, "127.0.0.1", "127.0.0.2");  // the Icecast card is 127.0.0.2
    CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback, "127.0.0.2"});
    CHECK(rig.answers(kLoopback));
    CHECK(rig.answers("127.0.0.2"));
    CHECK(rig.status()["panel"]["addresses"] == json::array({kLoopback, "127.0.0.2"}));
  }
  // 127.0.0.2:<port> is in use when the panel starts: 127.0.0.1 is up, the card is retried
  // The blocker is a bp::TcpListener (SO_REUSEADDR only). An httplib::Server would set SO_REUSEPORT,
  // and on Linux the panel's own listener could then share the address and the port with it.
  std::string blocker_err;
  auto blocker = bp::TcpListener::listen("127.0.0.2", 0, &blocker_err);
  REQUIRE_MESSAGE(blocker, blocker_err);
  const uint16_t port = blocker->port();
  {
    PanelRig rig(true, "127.0.0.1", "127.0.0.2", port);
    CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback});
    CHECK(rig.server.waiting_address() == "127.0.0.2");
    CHECK(rig.answers(kLoopback));
    CHECK_FALSE(rig.server.retry_waiting_address());
    blocker.reset();  // the address is free again
    CHECK(rig.server.retry_waiting_address());
    CHECK(rig.server.addresses() == std::vector<std::string>{kLoopback, "127.0.0.2"});
    CHECK(rig.server.waiting_address().empty());
    CHECK(rig.answers("127.0.0.2"));
  }
}
#endif

TEST_CASE("encoder HTTP: the address change notice follows the Icecast card; the status shows the panel's addresses") {
  Fixture f;  // 127.0.0.1, not following the card
  f.setup_and_login();
  const json s = f.get("/api/status");
  CHECK(s["panel"]["port"] == f.server->port());
  CHECK(s["panel"]["addresses"] == json::array({kLoopback}));

  // to the Icecast card (automatic): the same listeners, no notice
  auto r = f.put("/api/config", {{"http_bind_icecast", true}});
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK(json::parse(r->body)["notices"].empty());
  CHECK(f.file()["http_bind_icecast"] == true);
  CHECK(f.file()["http_bind"] == kLoopback);  // always an address, for a 1.6.0 reader
  // another card while the panel follows it: http_bind follows (the card and the old bind are both 127.0.0.1
  // here, so this checks the notice and the state; the sync itself is tested in 'encoder config: the panel on the Icecast card keeps http_bind an IPv4 address')
  r = f.put("/api/config", {{"icecast_interface_ip", kLoopback}});
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(f.engine.config().http_bind == kLoopback);
  // every card: a new address
  r = f.put("/api/config", {{"http_bind_icecast", false}, {"http_bind", "0.0.0.0"}});
  REQUIRE(r);
  CHECK(r->status == 200);
  json body = json::parse(r->body);
  REQUIRE(body["notices"].size() == 1);
  CHECK(body["notices"][0].get<std::string>().find("Nowy adres panelu (0.0.0.0:") == 0);
  CHECK(f.file()["http_bind_icecast"] == false);
  CHECK(f.file()["http_bind"] == "0.0.0.0");
  // back to the card: 127.0.0.1 and the card's address (the same here: one address)
  r = f.put("/api/config", {{"http_bind_icecast", true}});
  REQUIRE(r);
  body = json::parse(r->body);
  REQUIRE(body["notices"].size() == 1);
  CHECK(body["notices"][0].get<std::string>().find("zadziała po ponownym uruchomieniu usługi") != std::string::npos);
  // the card is automatic again: the panel is on this computer only, and the notice says why
  r = f.put("/api/config", {{"http_bind", "0.0.0.0"}, {"http_bind_icecast", false}});
  REQUIRE(r);
  r = f.put("/api/config", {{"http_bind_icecast", true}, {"icecast_interface_ip", ""}});
  REQUIRE(r);
  body = json::parse(r->body);
  REQUIRE(body["notices"].size() == 1);
  CHECK(body["notices"][0].get<std::string>().find("automatycznie") != std::string::npos);
}

TEST_CASE("encoder HTTP: a PUT with http_bind alone (an old client) takes the panel off the Icecast card and applies the address") {
  Fixture f;
  f.setup_and_login();
  REQUIRE(f.put("/api/config", {{"icecast_interface_ip", kLoopback}, {"http_bind_icecast", true}})->status == 200);
  REQUIRE(f.engine.config().http_bind_icecast);
  // 1.6.0 clients know no http_bind_icecast: their address is what they get
  auto r = f.put("/api/config", {{"http_bind", "0.0.0.0"}});
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK_FALSE(f.engine.config().http_bind_icecast);
  CHECK(f.engine.config().http_bind == "0.0.0.0");
  CHECK(f.file()["http_bind_icecast"] == false);
  CHECK(f.file()["http_bind"] == "0.0.0.0");
  // a request that names the flag keeps it: the 1.7 panel sends both
  r = f.put("/api/config", {{"http_bind", kLoopback}, {"http_bind_icecast", true}});
  REQUIRE(r);
  CHECK(r->status == 200);
  CHECK(f.engine.config().http_bind_icecast);
  // a request without http_bind leaves the flag alone
  r = f.put("/api/config", {{"http_port", 8071}});
  REQUIRE(r);
  CHECK(f.engine.config().http_bind_icecast);
}

TEST_CASE("encoder HTTP: aoip_bind_card is saved, kept by other saves, exported, and an import without the key keeps it") {
  Fixture f;
  f.setup_and_login();
  CHECK(f.get("/api/config")["aoip_bind_card"] == true);  // the default; the panel has no control for it
  auto r = f.put("/api/config", {{"aoip_bind_card", false}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["aoip_bind_card"] == false);
  CHECK_FALSE(f.engine.config().aoip_bind_card);
  // a save of other settings (the panel sends only what it shows) keeps it
  r = f.put("/api/config", {{"ptp_domain", 5}});
  REQUIRE_MESSAGE(r->status == 200, r->body);
  CHECK(f.file()["aoip_bind_card"] == false);
  CHECK(f.get("/api/config")["aoip_bind_card"] == false);
  // export carries it; an import of that file keeps it
  json file = json::parse(f.client->Get("/api/config/export", f.auth)->body);
  CHECK(file["aoip_bind_card"] == false);
  auto done = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  CHECK_FALSE(f.engine.config().aoip_bind_card);
  // a file written before 1.7.0 has no such key: this computer keeps its own value
  file.erase("aoip_bind_card");
  auto p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  REQUIRE_MESSAGE(p->status == 200, p->body);
  CHECK(json::parse(p->body)["settings_changed"] == json::array());
  done = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(done);
  REQUIRE_MESSAGE(done->status == 200, done->body);
  CHECK_FALSE(f.engine.config().aoip_bind_card);
  CHECK(f.file()["aoip_bind_card"] == false);
  // a file that says true changes it, and the preview lists it
  file["aoip_bind_card"] = true;
  p = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(p);
  CHECK(json::parse(p->body)["settings_changed"] == json::array({"aoip_bind_card"}));
  done = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(done);
  CHECK(f.engine.config().aoip_bind_card);
}

TEST_CASE("encoder HTTP: an import with the panel on the Icecast card says when it will be on 127.0.0.1 only") {
  Fixture f;
  f.setup_and_login();
  json file = json::parse(f.client->Get("/api/config/export?secrets=1", f.auth)->body);
  CHECK(file.contains("http_bind_icecast"));

  // a card of this computer: no warning about the panel
  file["http_bind_icecast"] = true;
  file["icecast_interface_ip"] = kLoopback;
  auto r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  json p = json::parse(r->body);
  CHECK(p["ok"] == true);
  CHECK(p["warnings"].empty());
  CHECK(p["settings_changed"] == json::array({"icecast_interface_ip", "http_bind_icecast"}));

  // a card of another computer: automatic, with the warning, and the panel on 127.0.0.1 only
  file["icecast_interface_ip"] = "192.0.2.1";
  file["http_bind"] = "192.0.2.1";
  r = f.client->Post("/api/config/import?dry_run=1", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  p = json::parse(r->body);
  CHECK(p["ok"] == true);
  REQUIRE(p["warnings"].size() == 2);
  CHECK(p["warnings"][0]["field"] == "icecast_interface_ip");
  CHECK(p["warnings"][1]["field"] == "http_bind");
  CHECK(p["warnings"][1]["message"] ==
        "Panel będzie dostępny tylko na tym komputerze (127.0.0.1), dopóki nie wybierzesz karty sieciowej Icecast.");
  r = f.client->Post("/api/config/import", f.auth, file.dump(), "application/json");
  REQUIRE(r);
  CHECK_MESSAGE(r->status == 200, r->body);
  CHECK(f.engine.config().http_bind_icecast);
  CHECK(f.engine.config().icecast_interface_ip.empty());
  CHECK(f.engine.config().http_bind == kLoopback);
  CHECK(f.file()["http_bind"] == kLoopback);

  // a 1.6 file: 0.0.0.0 with a card chosen becomes "follow the card"
  REQUIRE(f.put("/api/config", {{"http_bind_icecast", false}, {"http_bind", "0.0.0.0"}})->status == 200);
  json old = {{"version", 1}, {"http_bind", "0.0.0.0"}, {"icecast_interface_ip", kLoopback}, {"stations", json::array()}};
  r = f.client->Post("/api/config/import?dry_run=1", f.auth, old.dump(), "application/json");
  REQUIRE(r);
  REQUIRE_MESSAGE(r->status == 200, r->body);
  p = json::parse(r->body);
  CHECK(p["warnings"].empty());
  const json changed = p["settings_changed"];
  CHECK(std::find(changed.begin(), changed.end(), "http_bind_icecast") != changed.end());
}

TEST_CASE("encoder HTTP: the export carries the panel choice") {
  Fixture f;
  f.setup_and_login();
  CHECK(f.get("/api/config")["http_bind_icecast"] == false);
  const json e = f.get("/api/config/export");
  CHECK(e["http_bind_icecast"] == false);
  CHECK(e["http_bind"] == kLoopback);
}

#endif  // BAM_WITH_CODECS
