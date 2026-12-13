// server.hpp - method registry and dispatch on top of the transport server.
//
// Requests arrive on an I/O thread. The method is looked up there (an unknown method is
// answered at once); the handler then runs on a worker thread. Typed methods have
// their signature hash and argument count checked before the handler runs. The reply
// is sent after the handler returns.
#pragma once

#include "icpservice.h"
#include "rpc/signature.hpp"
#include "transport/endpoint.hpp"
#include "transport/io_runtime.hpp"

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// The reply a handler writes with icp_reply_set or icp_reply_error. Defined here, in
// the global namespace, because the C header declares it as an opaque struct.
struct icp_reply {
  enum class State { Empty, Result, Error };

  State state = State::Empty;
  std::vector<std::uint8_t> payload;
  std::string error;
  std::uint32_t max_payload = 0;
};

namespace icp::rpc {

struct Method {
  std::string name;
  icp_handler fn = nullptr;
  void* user_data = nullptr;
  std::optional<TypedMethod> typed;   // set for typed methods
};

struct ServerOptions {
  std::string auth_token;
  // false: methods may only be added before start (icp_server_*).
  // true:  methods may be added while running (the default server of icp_serve).
  bool allow_late_registration = false;
};

class Server {
 public:
  static constexpr int kDefaultWorkers = 2;
  static constexpr int kMaxWorkers = 256;

  Server(transport::Endpoint endpoint, ServerOptions options,
         std::shared_ptr<transport::IoRuntime> runtime = nullptr);   // nullptr: shared runtime
  ~Server();   // stop()

  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // Errors are thrown as transport::TransportError carrying an icp_status.

  // ICP_ERR_INVALID_ARG for a duplicate name, ICP_ERR_STATE after start (unless allowed).
  void add(Method method);

  // Starts workers (0 = kDefaultWorkers) and listening. ICP_ERR_STATE if started or
  // stopped before; ICP_ERR_INVALID_ARG if the endpoint cannot be used. A failed start
  // may be retried.
  void start(int worker_threads);

  // Stops accepting, closes connections, discards queued requests and waits for running
  // handlers. Idempotent. ICP_ERR_STATE when called from one of this server's handlers.
  void stop();

  // The actual endpoint after start ("tcp://127.0.0.1:50123"), "" before.
  const std::string& endpoint() const { return endpoint_text_; }

  bool in_handler_thread() const;
  bool is_running() const;

 private:
  struct Core;

  transport::Endpoint endpoint_;
  ServerOptions options_;
  std::shared_ptr<transport::IoRuntime> runtime_;
  std::shared_ptr<Core> core_;   // shared with the transport callbacks
  std::string endpoint_text_;

  mutable std::mutex mutex_;   // state changes
  enum class State { Created, Running, Stopped } state_ = State::Created;
};

}  // namespace icp::rpc
