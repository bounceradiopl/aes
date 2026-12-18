// SPDX-License-Identifier: GPL-3.0-or-later
#include <doctest/doctest.h>

#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "bam/platform/event.hpp"
#include "bam/platform/process.hpp"
#include "bam/platform/shm.hpp"
#include "bam/platform/time.hpp"
#include "bam/platform/udp.hpp"

namespace bp = bam::platform;

namespace {
std::string unique_name(const char* base) { return std::string(base) + std::to_string(bp::current_pid()); }

int recv_with_timeout(bp::UdpSocket& s, std::vector<uint8_t>& buf, int timeout_ms) {
  const int64_t end = bp::monotonic_ns() + int64_t(timeout_ms) * 1'000'000;
  while (bp::monotonic_ns() < end) {
    int n = s.recv(buf, nullptr);
    if (n >= 0) return n;
    bp::sleep_ns(1'000'000);
  }
  return -1;
}
}  // namespace

TEST_CASE("clocks") {
  const int64_t a = bp::monotonic_ns();
  bp::sleep_until_ns(a + 5'000'000);
  const int64_t b = bp::monotonic_ns();
  CHECK(b - a >= 5'000'000);
  CHECK(b - a < 25'000'000);
  CHECK(bp::realtime_ns() > 1'600'000'000LL * 1'000'000'000);
}

TEST_CASE("shared memory is shared") {
  const std::string name = unique_name("bamtest.shm.");
  bool existed = true;
  std::string err;
  auto a = bp::SharedMemory::create(name, 1 << 20, &existed, &err);
  REQUIRE_MESSAGE(a, err);
  CHECK_FALSE(existed);
  auto b = bp::SharedMemory::open(name, 1 << 20, &err);
  REQUIRE_MESSAGE(b, err);
  std::memcpy(a->data(), "hello", 6);
  CHECK(std::string(static_cast<const char*>(b->data())) == "hello");
  bp::SharedMemory::remove(name);
}

TEST_CASE("named event") {
  const std::string name = unique_name("bamtest.ev.");
  std::string err;
  auto ev = bp::NamedEvent::create(name, &err);
  REQUIRE_MESSAGE(ev, err);
  auto other = bp::NamedEvent::open(name, &err);
  REQUIRE_MESSAGE(other, err);
  CHECK_FALSE(other->wait(10));
  ev->signal();
  ev->signal();  // auto-reset: two signals do not queue up
  CHECK(other->wait(100));
  CHECK_FALSE(other->wait(10));
  bp::NamedEvent::remove(name);
}

TEST_CASE("process helpers") {
  CHECK(bp::process_alive(bp::current_pid()));
  CHECK_FALSE(bp::process_alive(0));
}

TEST_CASE("executable directory holds the test binary") {
  const std::string dir = bp::executable_dir();
  REQUIRE_FALSE(dir.empty());
  CHECK(dir.back() != '/');
  CHECK(dir.back() != '\\');
#ifdef _WIN32
  std::ifstream exe(dir + "\\bam_tests.exe", std::ios::binary);
#else
  std::ifstream exe(dir + "/bam_tests", std::ios::binary);
#endif
  CHECK(exe.good());
}

TEST_CASE("multicast sockets only receive their own groups") {
  const std::string iface = "127.0.0.1";  // tests never send multicast onto a real network
  std::string err;
  auto a = bp::UdpSocket::open(15004, &err);
  REQUIRE_MESSAGE(a, err);
  auto b = bp::UdpSocket::open(15004, &err);
  REQUIRE_MESSAGE(b, err);
  REQUIRE_MESSAGE(a->join("239.69.200.1", iface, "", &err), err);
  REQUIRE_MESSAGE(b->join("239.69.200.2", iface, "", &err), err);
  auto tx = bp::UdpSocket::open(0, &err);
  REQUIRE(tx);
  REQUIRE(tx->set_multicast_out(iface, 1, true));
  const std::vector<uint8_t> msg = {1, 2, 3, 4};
  REQUIRE(tx->send_to(msg, "239.69.200.1", 15004));
  std::vector<uint8_t> buf(64);
  CHECK(recv_with_timeout(*a, buf, 500) == 4);
  CHECK(recv_with_timeout(*b, buf, 100) == -1);
  while (a->recv(buf, nullptr) >= 0) {
  }  // macOS loopback may deliver a duplicate copy

  std::vector<bp::UdpSocket*> socks = {&*a, &*b};
  std::vector<uint8_t> ready;
  REQUIRE(tx->send_to(msg, "239.69.200.2", 15004));
  CHECK(bp::wait_readable(socks, 500, ready) >= 1);
  CHECK(ready[1] == 1);
  CHECK(ready[0] == 0);
}

TEST_CASE("recv reports the destination group on a shared socket") {
  const std::string iface = "127.0.0.1";
  std::string err;
  auto rx = bp::UdpSocket::open(15005, &err);
  REQUIRE_MESSAGE(rx, err);
  REQUIRE_MESSAGE(rx->join("239.69.200.11", iface, "", &err), err);
  REQUIRE_MESSAGE(rx->join("239.69.200.12", iface, "", &err), err);
  auto tx = bp::UdpSocket::open(0, &err);
  REQUIRE(tx);
  REQUIRE(tx->set_multicast_out(iface, 1, true));
  for (const char* group : {"239.69.200.11", "239.69.200.12"}) {
    const std::vector<uint8_t> msg = {9};
    REQUIRE(tx->send_to(msg, group, 15005));
    std::vector<uint8_t> buf(16);
    std::string from, to;
    const int64_t end = bp::monotonic_ns() + 500'000'000;
    int n = -1;
    while (n < 0 && bp::monotonic_ns() < end) {
      n = rx->recv(buf, &from, &to);
      if (n < 0) bp::sleep_ns(1'000'000);
    }
    REQUIRE(n == 1);
    CHECK(to == group);
    CHECK(from == "127.0.0.1");
    while (rx->recv(buf, nullptr) >= 0) {
    }
  }
}

// Port 15006 is private to these two cases (other cases use 15004/15005 and the encoder ports).
TEST_CASE("open with a local address still receives loopback multicast") {
  const std::string iface = "127.0.0.1";
  std::string err;
  auto rx = bp::UdpSocket::open(15006, &err, "127.0.0.1");
  REQUIRE_MESSAGE(rx, err);
  REQUIRE_MESSAGE(rx->join("239.69.200.21", iface, "", &err), err);
  auto tx = bp::UdpSocket::open(0, &err);
  REQUIRE(tx);
  REQUIRE(tx->set_multicast_out(iface, 1, true));
  const std::vector<uint8_t> msg = {7, 7};
  REQUIRE(tx->send_to(msg, "239.69.200.21", 15006));
  std::vector<uint8_t> buf(16);
  CHECK(recv_with_timeout(*rx, buf, 500) == 2);
}

// BounceAES Master's situation on the same PC: its socket is on 0.0.0.0 (same port, address reuse), the
// encoder's is bound to the card. One multicast datagram must reach both. On POSIX both are wildcard
// sockets; on Windows this is the co-residence half of the bind-to-card assumption. Port 15008 is private.
TEST_CASE("a wildcard socket and a socket bound to the card both receive the same multicast datagram") {
  constexpr uint16_t kPort = 15008;
  const std::string iface = "127.0.0.1";
  std::string err;
  auto wildcard = bp::UdpSocket::open(kPort, &err);
  REQUIRE_MESSAGE(wildcard, err);
  auto bound = bp::UdpSocket::open(kPort, &err, iface);
  REQUIRE_MESSAGE(bound, err);
  REQUIRE_MESSAGE(wildcard->join("239.69.200.31", iface, "", &err), err);
  REQUIRE_MESSAGE(bound->join("239.69.200.31", iface, "", &err), err);
  auto tx = bp::UdpSocket::open(0, &err);
  REQUIRE_MESSAGE(tx, err);
  REQUIRE(tx->set_multicast_out(iface, 1, true));
  const std::vector<uint8_t> msg = {5, 5, 5};
  REQUIRE(tx->send_to(msg, "239.69.200.31", kPort));
  std::vector<uint8_t> buf(16);
  CHECK_MESSAGE(recv_with_timeout(*wildcard, buf, 1000) == 3, "the wildcard socket (Master) got nothing");
  CHECK_MESSAGE(recv_with_timeout(*bound, buf, 1000) == 3, "the socket bound to the card (encoder) got nothing");
}

#ifdef _WIN32
TEST_CASE("open on Windows binds to the given local address") {
  std::string err;
  auto bad = bp::UdpSocket::open(15006, &err, "not-an-address");
  CHECK_FALSE(bad);
  CHECK(err.find("not-an-address") != std::string::npos);
  auto bad2 = bp::UdpSocket::open(15006, &err, "300.1.1.1");
  CHECK_FALSE(bad2);
  CHECK(err.find("300.1.1.1") != std::string::npos);
  // a literal that is not one of this computer's addresses cannot be bound
  auto foreign = bp::UdpSocket::open(15006, &err, "203.0.113.77");
  CHECK_FALSE(foreign);
  CHECK(err.find("203.0.113.77") != std::string::npos);
}

// The spec's negative test: a socket bound to one local address does not see a datagram that was sent
// to another local address. Windows has all of 127.0.0.0/8 on the loopback adapter, so 127.0.0.2 stands
// in for "another card". A wildcard socket on the same port is the control: it is what BounceAES Master
// has (0.0.0.0, same port, address reuse), and it must get the datagram for 127.0.0.2, which shows that
// the datagram was deliverable and that the bound socket's silence is the bind. Port 15007 is private.
TEST_CASE("open on Windows with a local address does not see a datagram sent to another local address") {
  constexpr uint16_t kPort = 15007;
  std::string err;
  auto bound = bp::UdpSocket::open(kPort, &err, "127.0.0.1");
  REQUIRE_MESSAGE(bound, err);
  auto wildcard = bp::UdpSocket::open(kPort, &err);
  REQUIRE_MESSAGE(wildcard, err);
  auto tx = bp::UdpSocket::open(0, &err);
  REQUIRE_MESSAGE(tx, err);
  std::vector<uint8_t> buf(16);

  // to the other address: only the wildcard socket gets it
  const std::vector<uint8_t> other = {2, 2, 2};
  REQUIRE(tx->send_to(other, "127.0.0.2", kPort));
  CHECK_MESSAGE(recv_with_timeout(*wildcard, buf, 1000) == 3, "the control socket got nothing: 127.0.0.2 is not usable here");
  CHECK_MESSAGE(recv_with_timeout(*bound, buf, 300) == -1, "the socket bound to 127.0.0.1 got a datagram sent to 127.0.0.2");

  // to its own address: it gets it. The control socket goes first: Windows delivers a unicast datagram
  // between sockets that share a port and an address reuse option in no guaranteed order.
  wildcard.reset();
  const std::vector<uint8_t> own = {1, 1};
  REQUIRE(tx->send_to(own, "127.0.0.1", kPort));
  CHECK(recv_with_timeout(*bound, buf, 1000) == 2);
}
#else
TEST_CASE("open on POSIX ignores the local address") {
  std::string err;
  // not an address at all, and not ours: both are ignored, the socket binds to 0.0.0.0
  auto a = bp::UdpSocket::open(15006, &err, "not-an-address");
  CHECK_MESSAGE(a, err);
  auto b = bp::UdpSocket::open(0, &err, "203.0.113.77");
  CHECK_MESSAGE(b, err);
}
#endif

TEST_CASE("interfaces are listed") {
  auto list = bp::list_interfaces();
  CHECK_FALSE(list.empty());
}
