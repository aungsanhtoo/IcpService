// connection_pool.hpp - one connection per peer, opened on first use (report 21.5).
//
// icp_call keeps its connections here. Each peer has a slot with its own lock, so a
// slow connect to one peer never delays calls to another, and threads that call a new
// peer at the same time open one connection, not one each.
//
// Calls are never repeated automatically: a call that fails because the connection
// dropped returns ICP_ERR_DISCONNECTED, since the request may already have run on the
// server. A connection found closed before sending is replaced, so the next call works.
#pragma once

#include "transport/client.hpp"
#include "transport/endpoint.hpp"
#include "transport/errors.hpp"

#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace icp::rpc {

class ConnectionPool {
 public:
  // 'options' is used for every connection (token, client name).
  explicit ConnectionPool(transport::ClientOptions options = {},
                          std::shared_ptr<transport::IoRuntime> runtime = nullptr);
  ~ConnectionPool();   // close_all()

  ConnectionPool(const ConnectionPool&) = delete;
  ConnectionPool& operator=(const ConnectionPool&) = delete;

  // Connect (if needed) and call within one timeout covering both; negative waits
  // without limit. Never throws.
  // 'context' (call chaining) is sent with the call; its deadline is set to the time
  // left after connecting.
  transport::CallResult call(const transport::Endpoint& peer, std::string_view method,
                             std::span<const std::uint8_t> request, std::chrono::milliseconds timeout,
                             std::optional<protocol::Context> context = std::nullopt,
                             std::shared_ptr<transport::CancelTarget> cancel = nullptr);

  // An open connection to the peer, connecting if needed. Throws TransportError.
  std::shared_ptr<transport::Client> get(const transport::Endpoint& peer, std::chrono::milliseconds timeout);

  // An open connection to the peer if there is one and nobody is connecting to it;
  // never waits. Used by asynchronous calls, which connect on another thread otherwise.
  std::shared_ptr<transport::Client> try_get(const transport::Endpoint& peer);

  // Closes every connection; calls waiting on them return ICP_ERR_DISCONNECTED. The
  // pool stays usable and reconnects on the next call.
  void close_all();

  // Number of peers with an open connection.
  std::size_t open_count() const;

  // The TLS context of connections to tls:// peers opened from now on (nullptr: none).
  void set_tls(std::shared_ptr<transport::TlsContext> tls);

 private:
  struct Slot {
    std::mutex mutex;   // held while connecting
    std::shared_ptr<transport::Client> client;
  };

  transport::ClientOptions options_;
  std::shared_ptr<transport::IoRuntime> runtime_;
  mutable std::mutex mutex_;
  std::unordered_map<std::string, std::shared_ptr<Slot>> slots_;   // key: normalized endpoint
};

}  // namespace icp::rpc
