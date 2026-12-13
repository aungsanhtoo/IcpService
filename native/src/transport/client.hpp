// client.hpp - one connection to a server: handshake, calls, request/response matching.
//
// call() is blocking and thread-safe: several threads may call at once on one client.
// Each request gets a new request id; the reply is matched by that id (report
// Section 5, RPC core). A call that times out is forgotten; a late reply is dropped.
#pragma once

#include "transport/endpoint.hpp"
#include "transport/errors.hpp"
#include "transport/io_runtime.hpp"
#include "transport/session.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace icp::transport {

struct ClientOptions {
  std::string auth_token;
  std::string name;                                          // shown to the server, e.g. "pc-a/ui"
  std::uint32_t max_payload = protocol::kDefaultMaxPayload;
};

class Client : public std::enable_shared_from_this<Client> {
 public:
  // Connects and completes the handshake within timeout (negative: wait forever).
  // Throws TransportError: ICP_ERR_TIMEOUT, ICP_ERR_DISCONNECTED, ICP_ERR_AUTH, ...
  static std::shared_ptr<Client> connect(const Endpoint& endpoint, ClientOptions options,
                                         std::chrono::milliseconds timeout,
                                         std::shared_ptr<IoRuntime> runtime = IoRuntime::shared());
  ~Client();

  // Blocking call. Never throws; errors are reported in the result.
  CallResult call(std::string_view method, std::span<const std::uint8_t> request,
                  std::chrono::milliseconds timeout,
                  const std::optional<protocol::Context>& context = std::nullopt);

  // One-way call: no reply. Returns ICP_OK once queued, or an error status.
  int notify(std::string_view method, std::span<const std::uint8_t> request, std::string* error = nullptr);

  // Closes the connection; waiting calls return ICP_ERR_DISCONNECTED. Idempotent.
  void close();

  bool is_open() const;
  const std::string& peer() const { return peer_; }

 private:
  using Promise = std::promise<CallResult>;

  Client(std::shared_ptr<IoRuntime> runtime, ClientOptions options, std::string peer);

  void on_frame(protocol::Frame&& frame);
  void on_close(const std::string& reason);
  void fail_all(const std::string& reason);

  std::shared_ptr<IoRuntime> runtime_;   // first member: destroyed last
  ClientOptions options_;
  std::string peer_;
  std::shared_ptr<Session> session_;
  std::atomic<std::uint64_t> next_id_{1};

  mutable std::mutex mutex_;
  std::unordered_map<std::uint64_t, std::shared_ptr<Promise>> pending_;
  std::shared_ptr<Promise> handshake_;   // until the handshake reply arrives
  bool closed_ = false;
  std::string close_reason_;
};

}  // namespace icp::transport
