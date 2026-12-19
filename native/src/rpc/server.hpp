// server.hpp - method registry and dispatch on top of the transport server.
//
// Requests arrive on an I/O thread. The method is looked up there (an unknown method is
// answered at once); the handler then runs on a worker thread. Typed methods have
// their signature hash and argument count checked before the handler runs. The reply
// is sent after the handler returns, or later when the handler deferred it
// (icp_reply_defer, Phase 3): the worker is then free while the reply is pending.
#pragma once

#include "icpservice.h"
#include "rpc/signature.hpp"
#include "transport/endpoint.hpp"
#include "transport/io_runtime.hpp"
#include "transport/tls.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace icp::transport {
class Session;
}
namespace icp::rpc {
struct CallScope;
class ObjectTable;
}

// The reply a handler writes with icp_reply_set or icp_reply_error. Defined here, in
// the global namespace, because the C header declares it as an opaque struct.
//
// The handler's reply lives on the worker's stack. icp_reply_defer moves what is needed
// to answer the call into a heap copy (deferred = true), which the application finishes
// later from any thread; finishing it sends the reply and deletes the copy.
struct icp_reply {
  enum class State { Empty, Result, Error, Deferred };

  State state = State::Empty;
  std::vector<std::uint8_t> payload;
  std::string error;
  std::uint32_t max_payload = 0;

  // Where the reply goes. On the stack reply 'session' points to the worker's copy; a
  // deferred reply owns its own (owned_session) and keeps the I/O runtime alive.
  const std::shared_ptr<icp::transport::Session>* session = nullptr;
  std::uint64_t request_id = 0;
  bool reply_wanted = false;
  const std::string* method = nullptr;
  bool deferred = false;
  std::shared_ptr<icp::transport::Session> owned_session;
  std::shared_ptr<void> keep_alive;
  std::string owned_method;
  // The call chain of the request (trace, deadline, hop, errors of nested calls).
  std::shared_ptr<icp::rpc::CallScope> scope;
  // icp_object_export: the server's objects, and the IDs exported through this reply
  // (freed again if the reply ends in an error or no reply is wanted).
  std::shared_ptr<icp::rpc::ObjectTable> objects;
  std::vector<std::uint64_t> exported;
};

namespace icp::rpc {

// icp_reply_defer: the heap copy of a handler's reply. Throws TransportError
// (ICP_ERR_STATE) if the reply was already set or deferred, or is itself deferred.
icp_reply* defer_reply(icp_reply& reply);

// Sends a deferred reply whose state is Result or Error, and deletes it.
void finish_deferred(icp_reply* reply) noexcept;

// icp_object_export. Throws TransportError (ICP_ERR_STATE) if the reply was already sent
// (a stack reply that was deferred) or the server is stopping.
std::uint64_t export_object(icp_reply& reply, void* object, icp_object_handler handler, icp_object_free on_free);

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

  // Requests waiting for a worker, at most (count and payload bytes). Beyond either limit a
  // call gets ICP_ERR_BUSY at once and a one-way call is dropped, so a client that sends
  // faster than the handlers run cannot make the server's memory grow without bound.
  std::size_t max_queued = 10000;
  std::size_t max_queued_bytes = 256u * 1024 * 1024;

  // Events waiting to be written to one connection, at most (Phase 4; see Session).
  std::size_t max_queued_events = 1000;
  std::size_t max_queued_event_bytes = 16u * 1024 * 1024;
};

// Topics of events: like method names, 1 to 255 bytes without NUL. Returns "" if valid,
// else why not.
std::string check_topic(std::string_view topic);

// The reserved methods a client subscribes and unsubscribes with; the payload is the topic.
inline constexpr std::string_view kSubscribeMethod = "#sub";
inline constexpr std::string_view kUnsubscribeMethod = "#unsub";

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

  // One-way requests dropped because the queue was full (for tests and diagnostics).
  std::uint64_t dropped_notifications() const;

  // Events (Phase 4): sends 'data' to every connection subscribed to 'topic'. Never
  // blocks. Returns the number of connections it was queued for. ICP_ERR_INVALID_ARG for
  // a bad topic or data larger than the payload limit, ICP_ERR_STATE when not running.
  std::size_t publish(const std::string& topic, std::span<const std::uint8_t> data);
  // Events dropped for slow subscribers, on connections open now (for tests and diagnostics).
  std::uint64_t dropped_events() const;

  // Phase 4: admit more accounts to a pipe:// server (see icp_server_set_pipe_access).
  // Throws TransportError: ICP_ERR_STATE once started; ICP_ERR_INVALID_ARG for a tcp://
  // server, off Windows, or an unknown account or invalid SDDL.
  void set_pipe_access(const std::string& accounts);

  // Phase 5: the TLS configuration of a tls:// server (see icp_server_set_tls); reads the
  // files now. Throws TransportError: ICP_ERR_STATE once started; ICP_ERR_INVALID_ARG for a
  // server that is not tls://, or a file that cannot be used.
  void set_tls(const transport::TlsConfig& config);

  // Phase 5: who may call the methods matching 'pattern' (see icp_server_allow): a method
  // name, a prefix ending in '*' ("Motion.*"), or "*" for every method without a more
  // specific rule. 'names' is a comma-separated list of verified caller names (compared
  // without case), "*" for any caller with a verified name, "" for no caller; nullopt
  // removes the rule. Methods without a rule are open to every connected client. Allowed
  // at any time; applies to requests that arrive afterwards. Throws TransportError
  // (ICP_ERR_INVALID_ARG) for an invalid pattern.
  void allow(const std::string& pattern, const std::optional<std::string>& names);
  // The checks of allow on a pattern alone (throws as allow does).
  static void check_pattern(const std::string& pattern);

  // Remote objects (Phase 3, task 6): see objects.hpp.
  bool revoke(std::uint64_t id);   // false: no such object
  void set_object_grace(std::chrono::milliseconds grace);
  std::size_t object_count() const;

 private:
  struct Core;

  transport::Endpoint endpoint_;
  ServerOptions options_;
  std::string pipe_access_;   // resolved (transport::resolve_pipe_access)
  std::shared_ptr<transport::TlsContext> tls_;
  std::shared_ptr<transport::IoRuntime> runtime_;
  std::shared_ptr<Core> core_;   // shared with the transport callbacks
  std::string endpoint_text_;

  mutable std::mutex mutex_;   // state changes
  enum class State { Created, Running, Stopped } state_ = State::Created;
};

}  // namespace icp::rpc
