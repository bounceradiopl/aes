// SPDX-License-Identifier: GPL-3.0-or-later
#include "icecast_input.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <system_error>

#include "bam/encoder/icecast.hpp"
#include "bam/log.hpp"
#include "bam/platform/tcp.hpp"

namespace bam::encoder {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr int kSliceMs = 200;              // longest single wait on the network or on the stop flag
constexpr int kReadTimeoutMs = 10000;      // no data for this long: the connection is dropped
constexpr int kConnectTimeoutMs = 5000;    // TCP connect
constexpr int kConnectDeadlineMs = 10000;  // name lookup + connect
constexpr size_t kMaxHead = 16 * 1024;     // the response head
constexpr size_t kDetectBytes = 1024;      // audio bytes the format detection looks at
constexpr int kDetectWaitMs = 3000;        // ... or what arrived by then
constexpr double kHoldAboveMs = 1050;      // the reader waits while the buffer holds more than the 1 s target + 50 ms (a burst)
constexpr size_t kPieceBytes = 256;        // compressed bytes per decoder call: 64 ms at 32 kb/s
constexpr double kRetryResetS = 10;        // a connection that streamed this long restarts the schedule
constexpr size_t kMaxMetaint = 1u << 20;
constexpr uint32_t kMinRate = 8000, kMaxRate = 192000;
constexpr auto kRepeatLog = std::chrono::minutes(10);

std::mutex g_hook_m;
std::vector<int> g_retry_override;
std::atomic<int> g_read_timeout_override{0};

std::vector<int> retry_schedule() {
  {
    std::lock_guard lk(g_hook_m);
    if (!g_retry_override.empty()) return g_retry_override;
  }
  return icecast_retry_schedule_ms();
}

int read_timeout_ms() {
  const int v = g_read_timeout_override.load();
  return v > 0 ? v : kReadTimeoutMs;
}

std::string header_value(std::string_view v) {  // no control characters: nothing can inject a header
  std::string out;
  for (const char c : v)
    if (static_cast<unsigned char>(c) >= 0x20 && c != 0x7f) out += c;
  return out;
}

std::string lower(std::string_view s) {
  std::string o(s);
  for (char& c : o)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return o;
}

std::string trim(std::string_view s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
  return std::string(s.substr(b, e - b));
}

std::string build_request(const IcecastInputConfig& cfg, const std::string& host, uint16_t port, const std::string& path,
                          const std::string& user_agent) {
  std::string r = "GET " + path + " HTTP/1.0\r\n";
  r += "Host: " + header_value(host) + (port != 80 ? ":" + std::to_string(port) : std::string()) + "\r\n";
  r += "User-Agent: " + header_value(user_agent) + "\r\n";
  r += "Icy-MetaData: 1\r\n";
  r += "Accept: */*\r\n";
  if (!cfg.user.empty()) r += "Authorization: Basic " + icecast_base64(cfg.user + ":" + cfg.password) + "\r\n";
  r += "\r\n";
  return r;
}

struct ResponseHead {
  int code = 0;  // 0 = not an HTTP / ICY status line
  std::string content_type;
  size_t metaint = 0;
  bool bad_metaint = false;  // icy-metaint is not a number up to kMaxMetaint
};

// "HTTP/1.x NNN ..." or "ICY NNN ..." followed by header lines.
ResponseHead parse_head(const std::string& text) {
  ResponseHead h;
  size_t pos = 0;
  bool first = true;
  while (pos < text.size()) {
    size_t eol = text.find('\n', pos);
    if (eol == std::string::npos) eol = text.size();
    const std::string line = trim(std::string_view(text).substr(pos, eol - pos));
    pos = eol + 1;
    if (first) {
      first = false;
      if (line.rfind("HTTP/1.", 0) != 0 && line.rfind("ICY ", 0) != 0) return h;
      const size_t sp = line.find(' ');
      if (sp == std::string::npos || sp + 4 > line.size()) return h;
      int code = 0;
      for (size_t i = sp + 1; i < sp + 4; ++i) {
        if (line[i] < '0' || line[i] > '9') return h;
        code = code * 10 + (line[i] - '0');
      }
      h.code = code;
      continue;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos) continue;
    const std::string name = lower(trim(std::string_view(line).substr(0, colon)));
    const std::string value = trim(std::string_view(line).substr(colon + 1));
    if (name == "content-type") {
      h.content_type = value;
    } else if (name == "icy-metaint") {
      size_t n = 0;
      bool ok = !value.empty() && value.size() <= 8;
      for (char c : value) {
        if (c < '0' || c > '9') ok = false;
        else n = n * 10 + size_t(c - '0');
      }
      if (ok && n <= kMaxMetaint) h.metaint = n;
      else h.bad_metaint = true;
    }
  }
  return h;
}

std::string refusal_text(int code) {
  if (code == 401 || code == 403) return "błędny login (" + std::to_string(code) + ")";
  return "serwer odpowiedział " + std::to_string(code);
}

// Result of one TcpStream::connect() on a helper thread (so a stuck name lookup cannot hold up
// the destructor).
struct ConnectJob {
  std::mutex m;
  std::condition_variable cv;
  bool done = false;
  bool abandoned = false;
  std::optional<platform::TcpStream> stream;
  std::string error;
};

}  // namespace

void detail::IcyStripper::process(std::span<const uint8_t> in, std::vector<uint8_t>& audio) {
  if (metaint_ == 0) {
    audio.insert(audio.end(), in.begin(), in.end());
    return;
  }
  size_t i = 0;
  while (i < in.size()) {
    if (skip_ > 0) {
      const size_t n = std::min(skip_, in.size() - i);
      skip_ -= n;
      i += n;
      if (skip_ == 0) until_meta_ = metaint_;
    } else if (need_length_) {
      skip_ = size_t(in[i++]) * 16;
      need_length_ = false;
      if (skip_ == 0) until_meta_ = metaint_;
    } else {
      const size_t n = std::min(until_meta_, in.size() - i);
      audio.insert(audio.end(), in.begin() + static_cast<std::ptrdiff_t>(i), in.begin() + static_cast<std::ptrdiff_t>(i + n));
      until_meta_ -= n;
      i += n;
      if (until_meta_ == 0) need_length_ = true;
    }
  }
}

namespace testing {
void set_icecast_input_retry_schedule_ms(std::vector<int> schedule) {
  std::lock_guard lk(g_hook_m);
  g_retry_override = std::move(schedule);
}
void set_icecast_input_read_timeout_ms(int ms) { g_read_timeout_override = ms; }
}  // namespace testing

IcecastInput::IcecastInput(IcecastInputConfig cfg, std::string user_agent, std::string local_ip)
    : cfg_(std::move(cfg)), user_agent_(std::move(user_agent)), local_ip_(std::move(local_ip)) {
  if (!cfg_.enabled) return;
  std::string error;
  const auto url = parse_icecast_url(cfg_.url, &error);
  if (!url) {
    status_.state = IcecastInputStatus::State::Error;
    status_.error = error;
    return;
  }
  host_ = url->host;
  port_ = url->port;
  path_ = url->path.substr(0, url->path.find('#'));  // a #fragment is for the browser, not the server
  if (path_.empty() || path_[0] != '/') path_.insert(path_.begin(), '/');
  // the log gets the host and the path, never the query (it may hold a token)
  log_name_ = "Wejście Icecast (" + host_ + ":" + std::to_string(port_) + path_.substr(0, path_.find('?')) + "): ";
  status_.state = IcecastInputStatus::State::Connecting;
  thread_ = std::thread([this] { run(); });
}

IcecastInput::~IcecastInput() {
  {
    std::lock_guard lk(m_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

bool IcecastInput::pull(float* out, size_t frames, double dt_seconds) {
  if (!connected_.load(std::memory_order_acquire)) {
    std::memset(out, 0, frames * 2 * sizeof(float));
    return false;
  }
  return buffer_.pull(out, frames, dt_seconds);
}

IcecastInputStatus IcecastInput::status() const {
  IcecastInputStatus s;
  {
    std::lock_guard lk(m_);
    s = status_;
    if (s.state == IcecastInputStatus::State::Error && retry_until_ != Clock::time_point{}) {
      const auto left = std::chrono::duration_cast<milliseconds>(retry_until_ - Clock::now()).count();
      s.retry_in_s = left > 0 ? static_cast<int>((left + 999) / 1000) : 0;
    }
  }
  s.buffer = buffer_.stats();
  // the connection delivers audio (Playing) but the buffer is filling or ran dry: nothing is heard yet
  if (s.state == IcecastInputStatus::State::Playing && !s.buffer.playing) s.state = IcecastInputStatus::State::Buffering;
  return s;
}

void IcecastInput::set_state(IcecastInputStatus::State state, const std::string& error) {
  std::lock_guard lk(m_);
  status_.state = state;
  status_.error = error;
  if (state != IcecastInputStatus::State::Error) retry_until_ = Clock::time_point{};
}

bool IcecastInput::wait_for(int ms) {
  std::unique_lock lk(m_);
  return !cv_.wait_for(lk, milliseconds(ms), [this] { return stop_.load(); });
}

void IcecastInput::run() {
  const std::string& who = log_name_;
  size_t retry = 0;
  bool first = true;
  std::string last_logged;
  Clock::time_point last_log_at{};
  while (!stop_) {
    {
      std::lock_guard lk(m_);
      if (!first) ++status_.reconnects;
    }
    first = false;
    set_state(IcecastInputStatus::State::Connecting, {});
    std::string error;
    double streamed_s = 0;
    session(error, streamed_s);
    connected_.store(false, std::memory_order_release);
    buffer_.reset();
    if (stop_) break;
    if (error.empty()) error = "połączenie zakończone";
    // each loss of a working stream is logged; the same failure to connect again and again only every 10 minutes
    if (streamed_s > 0 || error != last_logged || Clock::now() - last_log_at >= kRepeatLog) {
      log_warning(who + error);
      last_logged = error;
      last_log_at = Clock::now();
    }
    if (streamed_s >= kRetryResetS) retry = 0;
    const std::vector<int> schedule = retry_schedule();
    const int delay = schedule[std::min(retry, schedule.size() - 1)];
    ++retry;
    {
      std::lock_guard lk(m_);
      status_.state = IcecastInputStatus::State::Error;
      status_.error = error;
      status_.info = {};
      retry_until_ = Clock::now() + milliseconds(delay);
    }
    if (!wait_for(delay)) break;
  }
  set_state(IcecastInputStatus::State::Off, {});
}

bool IcecastInput::connect_to(platform::TcpStream& out, std::string& error) {
  auto job = std::make_shared<ConnectJob>();
  auto work = [job, host = host_, port = port_, local_ip = local_ip_] {
    std::string err;
    auto s = platform::TcpStream::connect(host, port, kConnectTimeoutMs, &err, local_ip);
    std::lock_guard lk(job->m);
    job->stream = std::move(s);
    job->error = std::move(err);
    job->done = true;
    job->cv.notify_all();
  };
  try {
    std::thread(work).detach();  // after an abandoned wait it ends on its own and the socket closes with the job
  } catch (const std::system_error&) {
    work();
  }
  const auto deadline = Clock::now() + milliseconds(kConnectDeadlineMs);
  std::unique_lock lk(job->m);
  while (!job->done) {
    const bool timed_out = Clock::now() >= deadline;
    if (stop_ || timed_out) {
      job->abandoned = true;
      if (timed_out) error = std::string(kIcecastErrUnreachable);
      return false;
    }
    job->cv.wait_for(lk, milliseconds(kSliceMs));
  }
  if (!job->stream) {
    if (job->error.rfind("nie można rozwiązać", 0) == 0) error = "nie znaleziono serwera " + header_value(host_);
    else if (job->error.rfind(platform::kTcpBindErrorPrefix, 0) == 0) error = icecast_card_error(local_ip_);
    else error = std::string(kIcecastErrUnreachable);
    return false;
  }
  out = std::move(*job->stream);
  return true;
}

void IcecastInput::session(std::string& error, double& streamed_s) {
  streamed_s = 0;
  platform::TcpStream s;
  if (!connect_to(s, error)) return;

  // ---- request ----
  const int read_timeout = read_timeout_ms();
  const std::string request = build_request(cfg_, host_, port_, path_, user_agent_);
  const auto* req = reinterpret_cast<const uint8_t*>(request.data());
  auto deadline = Clock::now() + milliseconds(read_timeout);
  for (size_t sent = 0; sent < request.size();) {
    if (stop_) return;
    if (Clock::now() >= deadline) {
      error = "serwer nie odpowiada";
      return;
    }
    const int n = s.send_some(std::span(req + sent, request.size() - sent), kSliceMs);
    if (n < 0) {
      error = "serwer zamknął połączenie";
      return;
    }
    sent += static_cast<size_t>(n);
  }

  // ---- response head ----
  std::vector<uint8_t> raw;
  std::vector<uint8_t> buf(8192);
  size_t body_at = 0;
  for (;;) {
    const std::string_view view(reinterpret_cast<const char*>(raw.data()), raw.size());
    const size_t crlf = view.find("\r\n\r\n"), lf = view.find("\n\n");
    if (crlf != std::string_view::npos && (lf == std::string_view::npos || crlf + 4 <= lf + 2)) {
      body_at = crlf + 4;
      break;
    }
    if (lf != std::string_view::npos) {
      body_at = lf + 2;
      break;
    }
    if (raw.size() > kMaxHead) {
      error = "nieprawidłowa odpowiedź serwera";
      return;
    }
    if (stop_) return;
    if (Clock::now() >= deadline) {
      error = "serwer nie odpowiada";
      return;
    }
    const int n = s.recv_some(buf, kSliceMs);
    if (n < 0) {
      error = "serwer zamknął połączenie";
      return;
    }
    raw.insert(raw.end(), buf.begin(), buf.begin() + n);
  }
  const ResponseHead head = parse_head(std::string(reinterpret_cast<const char*>(raw.data()), body_at));
  if (head.code == 0) {
    error = "nieprawidłowa odpowiedź serwera";
    return;
  }
  if (head.code != 200) {
    error = refusal_text(head.code);
    return;
  }
  if (head.bad_metaint) {
    error = "nieprawidłowa odpowiedź serwera";
    return;
  }

  // ---- stream ----
  buffer_.reset();
  connected_.store(true, std::memory_order_release);
  detail::IcyStripper stripper(head.metaint);
  std::unique_ptr<StreamDecoder> decoder;
  std::vector<uint8_t> detect_buf, audio;
  std::vector<float> pcm;
  std::optional<Clock::time_point> first_audio, playing_since;
  DecodedInfo shown;
  bool got_audio_bytes = false;  // bytes of the stream (after the metadata) have arrived
  auto last_pcm = Clock::now();  // when audio was last decoded (or the stream started)
  deadline = Clock::now() + milliseconds(read_timeout);

  // Holds the reading back while the buffer is well filled (a server's burst at the start, or a
  // station that does not pull): TCP keeps the rest. This is not a lack of data, so the timers
  // restart. False when stopped.
  auto hold = [&]() {
    while (!stop_ && buffer_.stats().fill_ms > kHoldAboveMs) {
      wait_for(20);
      deadline = last_pcm = Clock::now();
      deadline += milliseconds(read_timeout);
    }
    return !stop_;
  };
  // Validates the decoded audio in `pcm` and queues it; false (with `error`) ends the connection.
  auto emit = [&]() {
    if (pcm.empty()) return true;
    const DecodedInfo info = decoder->info();
    if (info.sample_rate < kMinRate || info.sample_rate > kMaxRate) {
      error = "nieobsługiwana częstotliwość próbkowania: " + std::to_string(info.sample_rate) + " Hz (dozwolone 8000–192000 Hz)";
      return false;
    }
    buffer_.push(pcm.data(), pcm.size() / 2, info.sample_rate);
    pcm.clear();
    last_pcm = Clock::now();
    if (!playing_since) {
      playing_since = last_pcm;
      log_info(log_name_ + "odbiór strumienia " + info.codec + ", " + std::to_string(info.sample_rate) + " Hz");
    }
    const bool changed = info.sample_rate != shown.sample_rate || info.channels != shown.channels ||
                         info.bitrate_kbps != shown.bitrate_kbps || info.codec != shown.codec;
    if (changed) shown = info;
    std::lock_guard lk(m_);
    if (changed) status_.info = info;
    status_.state = IcecastInputStatus::State::Playing;
    status_.error.clear();
    return true;
  };
  // Feeds audio bytes to the decoder in small pieces, queueing the PCM of every call and
  // looking at the fill in between, so a piece can never carry the buffer past its limit.
  // False ends the connection (`error` empty: stopped).
  auto decode = [&](std::span<const uint8_t> bytes) {
    for (size_t pos = 0; pos < bytes.size(); pos += kPieceBytes) {
      if (!hold()) return false;
      std::string err;
      bool ok = decoder->feed(bytes.subspan(pos, std::min(kPieceBytes, bytes.size() - pos)), pcm, &err);
      ok = ok && emit();
      while (ok && decoder->pending()) {
        if (!hold()) return false;
        ok = decoder->feed({}, pcm, &err) && emit();
      }
      if (!ok) {
        if (error.empty()) error = err.empty() ? "błąd dekodowania strumienia" : err;
        return false;
      }
    }
    return true;
  };
  // The format from the Content-Type and the first audio bytes, then the decoder.
  auto start_decoder = [&]() {
    const StreamFormat fmt = detect_stream_format(head.content_type, detect_buf);
    if (fmt == StreamFormat::Unknown || fmt == StreamFormat::OggOther) {
      error = "nieobsługiwany format: " + stream_format_name(fmt);
      return false;
    }
    std::string err;
    decoder = make_stream_decoder(fmt, &err);
    if (!decoder) {
      error = err.empty() ? "nieobsługiwany format: " + stream_format_name(fmt) : err;
      return false;
    }
    std::vector<uint8_t> first;
    first.swap(detect_buf);
    return decode(first);
  };
  auto consume = [&](std::span<const uint8_t> bytes) {
    audio.clear();
    stripper.process(bytes, audio);
    if (audio.empty()) return true;
    got_audio_bytes = true;
    if (decoder) return decode(audio);
    if (!first_audio) first_audio = Clock::now();
    detect_buf.insert(detect_buf.end(), audio.begin(), audio.end());
    return detect_buf.size() < kDetectBytes || start_decoder();
  };

  const auto end_session = [&] {
    if (playing_since) streamed_s = std::chrono::duration<double>(Clock::now() - *playing_since).count();
  };
  if (body_at < raw.size() && !consume(std::span<const uint8_t>(raw).subspan(body_at))) return end_session();

  while (!stop_) {
    if (Clock::now() >= deadline) {
      error = "brak danych od serwera przez " + std::to_string(std::max(1, read_timeout / 1000)) + " s";
      break;
    }
    if (!decoder && first_audio && Clock::now() - *first_audio >= milliseconds(kDetectWaitMs) && !start_decoder()) break;
    if (got_audio_bytes && Clock::now() - last_pcm >= milliseconds(read_timeout)) {  // data keeps coming, none of it is sound
      error = "brak dźwięku w strumieniu (nierozpoznane dane)";
      break;
    }
    const int n = s.recv_some(buf, kSliceMs);
    if (n < 0) {
      error = "serwer zamknął połączenie";
      break;
    }
    if (n == 0) continue;
    deadline = Clock::now() + milliseconds(read_timeout);
    if (!consume(std::span<const uint8_t>(buf.data(), static_cast<size_t>(n)))) break;
  }
  end_session();
}

}  // namespace bam::encoder
