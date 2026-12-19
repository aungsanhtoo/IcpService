// endpoint.hpp - endpoint strings (Analysis Report Section 6.1).
//   tcp://127.0.0.1:5555     tcp://pc-b:5555     tcp://[::1]:5555
//   tls://pc-b:5555          TCP with TLS 1.3 (Phase 5); otherwise like tcp://
//   pipe://IcpService.Name   -> \\.\pipe\IcpService.Name (Windows, task 7)
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace icp::transport {

// icp_set_require_tls (Phase 5): when set, plain tcp:// on an address that is not loopback is
// refused, for servers (at start) and clients (at connect). Process-wide; thread-safe.
void set_require_tls(bool on);
bool require_tls();

struct Endpoint {
  enum class Kind { Tcp, Pipe };

  Kind kind = Kind::Tcp;
  std::string host;          // Tcp: name, IPv4 or IPv6 address (without brackets)
  std::uint16_t port = 0;    // Tcp: 0 lets the server choose a free port
  std::string pipe_name;     // Pipe: name without the \\.\pipe\ prefix
  bool tls = false;          // Tcp: tls:// (encrypted, mutual certificates)

  std::string to_string() const;
  bool operator==(const Endpoint&) const = default;
};

// Parses an endpoint string; returns nullopt and an explanation if it is invalid.
std::optional<Endpoint> parse_endpoint(std::string_view text, std::string* error = nullptr);

}  // namespace icp::transport
