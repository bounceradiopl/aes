// SPDX-License-Identifier: GPL-3.0-or-later
// AES67 inputs of the Bounce Encoder: one socket and RxStream per enabled input, writing a ring
// pair in process memory on the media clock (spec §4.1), and the network thread receiving them.
#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <mutex>
#include <optional>

#include "bam/config.hpp"  // ptime_us_to_frames
#include "bam/constants.hpp"
#include "bam/platform/time.hpp"
#include "bam/platform/udp.hpp"  // default_interface_ip
#include "bam/sdp.hpp"
#include "engine_internal.hpp"

namespace bam::encoder::detail {

namespace {
constexpr int64_t kTickNs = 5'000'000;  // RxStream::on_tick (underrun counting)
std::atomic<uint64_t> g_next_id{1};
std::atomic<int> g_live_rx{0};
std::atomic<int> g_live_lines{0};
std::atomic<int> g_fail_opens{0};  // test hook
std::atomic<int> g_retry_ms{0};    // test hook, 0 = kRetryNs
std::atomic<int> g_freed_on_rx{0};  // InputRx destroyed on a network thread (must stay 0)
thread_local bool t_rx_thread = false;
std::mutex g_iface_hook_m;
std::function<std::string()> g_iface_hook;  // test hook for default_interface_ip()
std::mutex g_card_opens_m;
bool g_record_card_opens = false;         // test hook
std::map<uint16_t, std::string> g_card_opens;  // test hook: port -> the card address of the last open
std::map<uint16_t, int> g_card_open_counts;     // test hook: port -> how many opens
std::atomic<bool> g_bind_card{true};            // EncoderConfig::aoip_bind_card (set by the engine)
std::mutex g_present_hook_m;
std::function<bool(const std::string&)> g_present_hook;  // test hook for address_present()
constexpr int64_t kRetryNs = 5'000'000'000;
}  // namespace

void set_bind_card(bool on) { g_bind_card.store(on); }

bool address_present(const std::string& ip) {
  {
    std::lock_guard lock(g_present_hook_m);
    if (g_present_hook) return g_present_hook(ip);
  }
  // an address Windows still lists on an adapter whose cable is out counts as absent (I1)
  for (const auto& i : platform::list_interfaces())
    if (i.ipv4 == ip && i.up) return true;
  return false;
}

std::optional<platform::UdpSocket> open_card_socket(uint16_t port, std::string* error, const std::string& card_ip) {
  // aoip_bind_card false: the 1.6 wildcard bind (the card is still where the group is joined)
  const std::string bind = g_bind_card.load() ? card_ip : std::string();
  {
    std::lock_guard lock(g_card_opens_m);
    if (g_record_card_opens) {
      g_card_opens[port] = bind;
      ++g_card_open_counts[port];
    }
  }
  return platform::UdpSocket::open(port, error, bind);
}

int64_t input_retry_ns() {
  const int ms = g_retry_ms.load();
  return ms > 0 ? int64_t(ms) * 1'000'000 : kRetryNs;
}

InputRx::InputRx() : id(g_next_id.fetch_add(1)) { g_live_rx.fetch_add(1); }
InputRx::~InputRx() {
  if (t_rx_thread) g_freed_on_rx.fetch_add(1);
  g_live_rx.fetch_sub(1);
}

std::string default_interface_ip() {
  {
    std::lock_guard lock(g_iface_hook_m);
    if (g_iface_hook) return g_iface_hook();
  }
  return platform::default_interface_ip();
}

std::shared_ptr<DelayLine> make_delay_line() {
  auto* line = new DelayLine();
  g_live_lines.fetch_add(1);
  return std::shared_ptr<DelayLine>(line, [](DelayLine* d) {
    delete d;
    g_live_lines.fetch_sub(1);
  });
}

namespace testing {
int live_input_receivers() { return g_live_rx.load(); }
int live_delay_lines() { return g_live_lines.load(); }
void fail_next_input_opens(int n) { g_fail_opens.store(n); }
void record_card_opens(bool on) {
  std::lock_guard lock(g_card_opens_m);
  g_record_card_opens = on;
  g_card_opens.clear();
  g_card_open_counts.clear();
}
int card_open_count(uint16_t port) {
  std::lock_guard lock(g_card_opens_m);
  const auto it = g_card_open_counts.find(port);
  return it == g_card_open_counts.end() ? 0 : it->second;
}
void set_address_present_hook(std::function<bool(const std::string&)> hook) {
  std::lock_guard lock(g_present_hook_m);
  g_present_hook = std::move(hook);
}
std::optional<std::string> last_card_open(uint16_t port) {
  std::lock_guard lock(g_card_opens_m);
  const auto it = g_card_opens.find(port);
  if (it == g_card_opens.end()) return std::nullopt;
  return it->second;
}
void set_input_retry_ms(int ms) { g_retry_ms.store(ms); }
int input_receivers_freed_on_rx_thread() { return g_freed_on_rx.load(); }
void set_default_interface_hook(std::function<std::string()> hook) {
  std::lock_guard lock(g_iface_hook_m);
  g_iface_hook = std::move(hook);
}
}  // namespace testing

float level_db(float linear) {
  if (!(linear > 0.0f)) return -120.0f;
  return std::max(-120.0f, 20.0f * std::log10(linear));
}

std::string input_key(const InputConfig& in, const std::string& iface) { return in.sdp + '|' + iface; }

std::shared_ptr<InputRx> make_input_rx(const InputConfig& in, const std::string& iface) {
  auto rx = std::make_shared<InputRx>();
  rx->key = input_key(in, iface);
  rx->latency_frames = ptime_us_to_frames(in.latency_us);
  const SdpParseResult parsed = parse_sdp(in.sdp);
  if (!parsed.stream) {
    rx->error = "nieprawidłowy SDP: " + parsed.error;
    return rx;
  }
  const SdpStream& s = *parsed.stream;
  rx->name = s.session_name;
  rx->group = s.multicast_address;
  rx->source = s.source_filter;
  rx->port = s.port;
  for (int ch = 0; ch < 2; ++ch) {
    rx->samples[ch].assign(kRingFrames, 0);
    rx->tags[ch].assign(kBlocksPerRing, 0);
    rx->rings[ch] = ChannelRing(rx->samples[ch].data(), rx->tags[ch].data());
  }
  // a socket that fails (port, interface not up yet, group refused) is tried again later
  rx->retryable = true;
  rx->attempted_ns = platform::monotonic_ns();
  std::string err;
  std::optional<platform::UdpSocket> sock;
  if (int n = g_fail_opens.load(); n > 0 && g_fail_opens.compare_exchange_strong(n, n - 1)) {
    err = "błąd testowy";
  } else {
    // Windows binds to the AoIP card (empty iface: 0.0.0.0); POSIX ignores the address
    sock = open_card_socket(s.port, &err, iface);
  }
  if (!sock) {
    rx->error = "gniazdo odbiorcze: " + err;
    return rx;
  }
  if (!sock->join(s.multicast_address, iface, s.source_filter, &err)) {
    rx->error = "dołączenie do grupy " + s.multicast_address + ": " + err;
    return rx;
  }
  rx->retryable = false;
  rx->socket = std::move(*sock);
  rx->stream = std::make_unique<RxStream>(s, rx->rings[0], rx->rings[1], rx->latency_frames, 1.0);
  return rx;
}

RxThread::RxThread(const ClockSource& clock) : clock_(clock), inputs_(std::make_shared<RxSet>()) {
  thread_ = std::thread([this] { run(); });
}

RxThread::~RxThread() { stop(); }

std::shared_ptr<const RxSet> RxThread::set_inputs(std::shared_ptr<const RxSet> inputs) {
  std::lock_guard lock(m_);
  std::swap(inputs_, inputs);
  return inputs;
}

std::shared_ptr<const RxSet> RxThread::snapshot() const {
  std::lock_guard lock(m_);
  return inputs_;
}

void RxThread::stop() {
  running_ = false;
  if (thread_.joinable()) thread_.join();
}

void RxThread::run() {
  platform::set_realtime_priority("Pro Audio");
  t_rx_thread = true;
  std::vector<uint8_t> buf(2048);
  std::vector<uint8_t> ready;
  std::vector<platform::UdpSocket*> socks;
  std::vector<InputRx*> owners;
  std::string from_ip, to_ip;
  int64_t last_tick = 0;
  while (running_) {
    const auto set = snapshot();  // keeps every input of this pass alive
    socks.clear();
    owners.clear();
    for (const auto& in : *set) {
      if (!in->stream) continue;
      socks.push_back(&in->socket);
      owners.push_back(in.get());
    }
    platform::wait_readable(socks, 2, ready);

    const MediaClock clk = clock_.get();
    for (size_t i = 0; i < socks.size(); ++i) {
      if (!ready[i]) continue;
      InputRx& in = *owners[i];
      int n;
      while ((n = socks[i]->recv(buf, &from_ip, &to_ip)) >= 0) {
        // a socket may see every group joined on its port (Windows, Linux): only our group,
        // and only our sender when the SDP names one
        if (to_ip != in.group) continue;
        if (!in.source.empty() && from_ip != in.source) continue;
        const int64_t now = platform::monotonic_ns();
        in.stream->on_packet(std::span<const uint8_t>(buf.data(), static_cast<size_t>(n)), clk.sample_at(now), now);
      }
    }
    const int64_t now = platform::monotonic_ns();
    if (now - last_tick >= kTickNs) {
      const uint64_t now_s = clk.sample_at(now);
      for (InputRx* in : owners) in->stream->on_tick(now_s);
      last_tick = now;
    }
  }
}

}  // namespace bam::encoder::detail
