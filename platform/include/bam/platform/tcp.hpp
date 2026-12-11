// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace bam::platform {

// Start of the error text TcpStream::connect() gives when the local address could not be used.
inline constexpr const char* kTcpBindErrorPrefix = "nie można użyć adresu lokalnego";

// Non-blocking IPv4 TCP client connection (Icecast PUT/SOURCE uploads).
class TcpStream {
 public:
  TcpStream() = default;
  TcpStream(TcpStream&& other) noexcept;
  TcpStream& operator=(TcpStream&& other) noexcept;
  TcpStream(const TcpStream&) = delete;
  TcpStream& operator=(const TcpStream&) = delete;
  ~TcpStream();

  // Resolves host (getaddrinfo, IPv4) and connects within timeout_ms. A non-empty local_ip (an
  // IPv4 literal) binds the socket to that local address before connecting, so the connection
  // leaves through the network card that owns it; when the address is not on this computer (or
  // is not an IPv4 literal) nothing is connected and *error starts with kTcpBindErrorPrefix.
  static std::optional<TcpStream> connect(const std::string& host, uint16_t port, int timeout_ms, std::string* error,
                                          const std::string& local_ip = {});

  bool send_all(std::span<const uint8_t> data, int timeout_ms);  // false on error/timeout
  int recv(std::span<uint8_t> buf, int timeout_ms);              // bytes, 0 = closed, -1 = timeout/error
  // Partial I/O for callers that wait in short slices (to stay stoppable) and must know exactly
  // how much went through: bytes moved (> 0), 0 = nothing within timeout_ms (0 = just check),
  // -1 = error or connection closed by the peer.
  int send_some(std::span<const uint8_t> data, int timeout_ms);
  int recv_some(std::span<uint8_t> buf, int timeout_ms);
  void close();
  bool valid() const { return fd_ != kInvalid; }
  intptr_t native() const { return fd_; }

 private:
  friend class TcpListener;
  static constexpr intptr_t kInvalid = -1;
  explicit TcpStream(intptr_t fd) : fd_(fd) {}
  intptr_t fd_ = kInvalid;
};

// TCP listener used by tests and local tools (e.g. the fake Icecast server).
class TcpListener {
 public:
  TcpListener() = default;
  TcpListener(TcpListener&& other) noexcept;
  TcpListener& operator=(TcpListener&& other) noexcept;
  TcpListener(const TcpListener&) = delete;
  TcpListener& operator=(const TcpListener&) = delete;
  ~TcpListener();

  static std::optional<TcpListener> listen(const std::string& ip, uint16_t port, std::string* error);  // port 0 = any
  uint16_t port() const { return port_; }
  std::optional<TcpStream> accept(int timeout_ms);
  bool valid() const { return fd_ != kInvalid; }

 private:
  static constexpr intptr_t kInvalid = -1;
  void close();
  intptr_t fd_ = kInvalid;
  uint16_t port_ = 0;
};

}  // namespace bam::platform
