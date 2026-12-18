// SPDX-License-Identifier: GPL-3.0-or-later
// PTP for the Bounce Encoder, modelled on the BounceAES Master PTP worker (engine/src/ptp_worker.cpp).
// Role slave (the default, spec §4.1) never transmits anything but Delay_Req; role auto or preferred
// (Bounce Encoder 1.5) may become the master. Until it follows a master the media clock keeps
// free-running on the local clock.
#include <algorithm>
#include <random>

#include "bam/constants.hpp"
#include "bam/log.hpp"
#include "bam/platform/time.hpp"
#include "engine_internal.hpp"

namespace bam::encoder::detail {

namespace {
const char* state_name(PtpState s) {
  switch (s) {
    case PtpState::Locked:
      return "zsynchronizowany";
    case PtpState::Holdover:
      return "holdover (brak mastera)";
    case PtpState::Listening:
      return "nasłuch";
    case PtpState::Master:
      return "master (ten komputer nadaje zegar)";
  }
  return "?";
}

ClockIdentity random_identity() {
  std::random_device rd;
  ClockIdentity id;
  for (auto& b : id.bytes) b = static_cast<uint8_t>(rd());
  id.bytes[3] = 0xFF;  // EUI-64 style marker, like identities derived from a MAC
  id.bytes[4] = 0xFE;
  return id;
}

bool sleep_while(const std::atomic<bool>& running, int64_t ns) {
  const int64_t end = platform::monotonic_ns() + ns;
  while (running && platform::monotonic_ns() < end) platform::sleep_ns(50'000'000);
  return running;
}
}  // namespace

PtpLocal ptp_local_from(const EncoderConfig& cfg) {
  PtpLocal l;
  l.role = cfg.ptp_role;
  l.announce.priority1 = static_cast<uint8_t>(std::clamp(cfg.ptp_priority1, 0, 255));  // validation already ran; defensive
  l.announce.priority2 = static_cast<uint8_t>(std::clamp(cfg.ptp_priority2, 0, 255));
  l.announce.clock_class = 248;  // default, not traceable
  l.announce.clock_accuracy = 0xFE;
  l.announce.variance = 0xFFFF;
  l.announce.time_source = 0xA0;  // internal oscillator
  return l;
}

PtpClient::PtpClient(ClockSource& clock, int domain, std::string iface, PtpLocal local)
    : clock_(clock), domain_(domain), iface_(std::move(iface)), self_(random_identity()), local_(std::move(local)) {
  status_.domain = static_cast<uint8_t>(domain);
  thread_ = std::thread([this] { run(); });
}

PtpClient::~PtpClient() { stop(); }

void PtpClient::stop() {
  running_ = false;
  if (thread_.joinable()) thread_.join();
}

void PtpClient::set_local(const PtpLocal& local) {
  {
    std::lock_guard lock(m_);
    // Every configuration save comes here: an unchanged role and priorities must not restart the
    // 3 s master qualification of the port or log the role line again.
    if (local_.role == local.role && local_.announce.priority1 == local.announce.priority1 &&
        local_.announce.priority2 == local.announce.priority2)
      return;
    local_ = local;
  }
  local_version_.fetch_add(1);
}

PtpStatus PtpClient::status() const {
  std::lock_guard lock(m_);
  return status_;
}

std::string PtpClient::error() const {
  std::lock_guard lock(m_);
  return error_;
}

void PtpClient::run() {
  std::vector<uint8_t> buf(1500);
  bool warned = false;
  while (running_) {
    std::string err;
    auto ev = platform::UdpSocket::open(kPtpEventPort, &err, iface_);
    auto gen = ev ? platform::UdpSocket::open(kPtpGeneralPort, &err, iface_) : std::nullopt;
    if (ev && gen) {
      if (!ev->join(kPtpGroup, iface_, "", &err) || !gen->join(kPtpGroup, iface_, "", &err)) {
        ev.reset();
      } else {
        // loopback: a master on the same host must see our Delay_Req
        ev->set_multicast_out(iface_, 1, true);
        gen->set_multicast_out(iface_, 1, true);
      }
    }
    if (!ev || !gen) {
      {
        std::lock_guard lock(m_);
        error_ = "PTP niedostępny: " + err;
      }
      if (!warned) log_error("PTP niedostępny: " + err + ". Wejścia działają na zegarze lokalnym.");
      warned = true;
      sleep_while(running_, 5'000'000'000);
      continue;
    }
    {
      std::lock_guard lock(m_);
      error_.clear();
    }
    warned = false;
    PtpLocal local;
    uint64_t local_version = local_version_.load();
    {
      std::lock_guard lock(m_);
      local = local_;
    }
    log_info("PTP: domena " + std::to_string(domain_) + ", rola " + ptp_role_name(local.role) + ", priorytet " +
             std::to_string(local.announce.priority1) + "/" + std::to_string(local.announce.priority2) + " na " +
             (iface_.empty() ? "domyślnej karcie" : iface_));

    PtpPort port(static_cast<uint8_t>(domain_), self_, clock_.get(), local);  // role slave: never a master
    PtpState last_state = PtpState::Listening;
    bool last_master = false;
    std::vector<platform::UdpSocket*> socks = {&*ev, &*gen};
    std::vector<uint8_t> ready;
    while (running_) {
      platform::wait_readable(socks, 10, ready);
      for (size_t i = 0; i < socks.size(); ++i) {
        if (!ready[i]) continue;
        int n;
        while ((n = socks[i]->recv(buf, nullptr)) >= 0) {
          const int64_t t = platform::monotonic_ns();  // software receive timestamp
          port.on_message(std::span<const uint8_t>(buf.data(), static_cast<size_t>(n)), t);
        }
      }
      if (const uint64_t v = local_version_.load(); v != local_version) {
        local_version = v;
        {
          std::lock_guard lock(m_);
          local = local_;
        }
        port.set_local(local);
        log_info(std::string("PTP: rola ") + ptp_role_name(local.role) + ", priorytet " + std::to_string(local.announce.priority1) +
                 "/" + std::to_string(local.announce.priority2));
      }
      const int64_t now = platform::monotonic_ns();
      // master side (only while this computer is the master; a slave gets nothing here)
      for (auto& out : port.poll_master(now)) {
        auto& sock = out.event_port ? *ev : *gen;
        const int64_t t1 = platform::monotonic_ns();  // software transmit timestamp
        sock.send_to(out.bytes, kPtpGroup, out.event_port ? kPtpEventPort : kPtpGeneralPort);
        if (out.needs_tx_time) port.on_sync_sent(out.sync_seq, t1);
      }
      if (auto req = port.poll_delay_req(now)) {
        const int64_t t3 = platform::monotonic_ns();
        ev->send_to(*req, kPtpGroup, kPtpEventPort);
        port.on_delay_req_sent(t3);
      }
      port.tick(now);

      const PtpStatus st = port.status();
      const bool stepped = port.consume_step();
      if (st.steps > 0) clock_.set(port.clock(), stepped);
      if (stepped) log_info("PTP: korekta skokowa zegara (" + std::to_string(st.steps) + ")");
      {
        std::lock_guard lock(m_);
        status_ = st;
      }
      if (st.has_master != last_master) {
        if (st.has_master) {
          log_info("PTP: master " + st.master.clock.to_string() + ", grandmaster " + st.grandmaster.to_string());
        } else {
          log_warning("PTP: brak mastera w sieci");
        }
        last_master = st.has_master;
      }
      if (st.state != last_state) {
        (st.state == PtpState::Holdover ? log_warning : log_info)(std::string("PTP: ") + state_name(st.state));
        last_state = st.state;
      }
    }
  }
}

}  // namespace bam::encoder::detail
