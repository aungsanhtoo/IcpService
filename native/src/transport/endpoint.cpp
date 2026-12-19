// endpoint.cpp - see endpoint.hpp.

#include "endpoint.hpp"

#include <atomic>
#include <charconv>

namespace icp::transport {

namespace {
std::atomic<bool> g_require_tls{false};
}  // namespace

void set_require_tls(bool on) { g_require_tls = on; }
bool require_tls() { return g_require_tls.load(); }

namespace {

std::optional<Endpoint> fail(std::string* error, std::string message) {
  if (error) *error = std::move(message);
  return std::nullopt;
}

}  // namespace

std::string Endpoint::to_string() const {
  if (kind == Kind::Pipe) return "pipe://" + pipe_name;
  const bool v6 = host.find(':') != std::string::npos;
  return (tls ? "tls://" : "tcp://") + (v6 ? "[" + host + "]" : host) + ":" + std::to_string(port);
}

std::optional<Endpoint> parse_endpoint(std::string_view text, std::string* error) {
  constexpr std::string_view tcp = "tcp://";
  constexpr std::string_view pipe = "pipe://";

  if (text.starts_with(pipe)) {
    const std::string_view name = text.substr(pipe.size());
    if (name.empty()) return fail(error, "pipe endpoint needs a name: pipe://Name");
    if (name.size() > 200) return fail(error, "pipe name longer than 200 characters");
    if (name.find_first_of("\\/") != std::string_view::npos)
      return fail(error, "pipe name must not contain '\\' or '/'");
    Endpoint ep;
    ep.kind = Endpoint::Kind::Pipe;
    ep.pipe_name = std::string(name);
    return ep;
  }

  constexpr std::string_view tls = "tls://";
  const bool is_tls = text.starts_with(tls);
  if (!text.starts_with(tcp) && !is_tls)
    return fail(error, "endpoint must start with tcp://, tls:// or pipe://, got '" + std::string(text) + "'");

  std::string_view rest = text.substr(tcp.size());   // "tls://" has the same length
  std::string_view host;
  std::string_view port;
  if (rest.starts_with('[')) {                        // [IPv6]:port
    const auto close = rest.find(']');
    if (close == std::string_view::npos || close + 1 >= rest.size() || rest[close + 1] != ':')
      return fail(error, "IPv6 endpoint must look like tcp://[::1]:5555");
    host = rest.substr(1, close - 1);
    port = rest.substr(close + 2);
  } else {
    const auto colon = rest.rfind(':');
    if (colon == std::string_view::npos) return fail(error, "tcp endpoint needs a port: tcp://host:port");
    host = rest.substr(0, colon);
    port = rest.substr(colon + 1);
    if (host.find(':') != std::string_view::npos)
      return fail(error, "IPv6 addresses need brackets: tcp://[::1]:5555");
  }
  if (host.empty()) return fail(error, "tcp endpoint needs a host");

  unsigned value = 0;
  const auto [end, ec] = std::from_chars(port.data(), port.data() + port.size(), value);
  if (port.empty() || ec != std::errc{} || end != port.data() + port.size() || value > 65535)
    return fail(error, "invalid port '" + std::string(port) + "'");

  Endpoint ep;
  ep.host = std::string(host);
  ep.port = static_cast<std::uint16_t>(value);
  ep.tls = is_tls;
  return ep;
}

}  // namespace icp::transport
