// client.hpp - one connection to a server: handshake, calls, request/response matching.
//
// call() is blocking and thread-safe: several threads may call at once on one client.
// call_async() returns at once and completes later. Each request gets a new request id;
// the reply is matched by that id (report Section 5, RPC core). A call that times out
// is forgotten; a late reply is dropped.
#pragma once

#include "transport/endpoint.hpp"
#include "transport/errors.hpp"
#include "transport/io_runtime.hpp"
#include "transport/session.hpp"
#include "transport/tls.hpp"

#include <asio/steady_timer.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace icp::transport {

// Heartbeats of a client connection. When the connection has received nothing, or sent
// nothing, for 'interval', the client sends a Heartbeat frame, which the server answers.
// When it has received nothing at all for 'timeout', the client closes the connection:
// waiting calls fail with ICP_ERR_DISCONNECTED. The client announces 'timeout' in the
// handshake, and the server closes the connection after the same silence from the
// client. An interval or timeout of 0 turns heartbeats off.
struct Heartbeat {
  std::chrono::milliseconds interval{1000};
  std::chrono::milliseconds timeout{3000};

  bool enabled() const { return interval.count() > 0 && timeout.count() > 0; }
};

// Process-wide heartbeat settings, used by connections opened later whose options
// leave 'heartbeat' unset. Thread-safe.
void set_default_heartbeat(Heartbeat heartbeat);
Heartbeat default_heartbeat();

struct ClientOptions {
  std::string auth_token;
  std::string name;                                          // shown to the server, e.g. "pc-a/ui"
  std::uint32_t max_payload = protocol::kDefaultMaxPayload;
  std::optional<Heartbeat> heartbeat;                        // unset: default_heartbeat()
  std::uint64_t client_id = 0;                               // "cid" in the handshake; 0: not sent
  bool events = true;                                        // "ev": accepts Event frames (Phase 4)
  std::shared_ptr<TlsContext> tls;                           // tls:// only, required there (Phase 5)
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
  // 'cancel' (optional): cancelling it ends the call with ICP_ERR_CANCELLED and, if the
  // server announced it, tells the server to stop the request.
  CallResult call(std::string_view method, std::span<const std::uint8_t> request,
                  std::chrono::milliseconds timeout,
                  const std::optional<protocol::Context>& context = std::nullopt,
                  std::shared_ptr<CancelTarget> cancel = nullptr);

  // Completion of an asynchronous call. Runs exactly once: on an I/O thread (reply,
  // timeout), on the thread that closes the client, or on the calling thread when the
  // call cannot be sent. It must return quickly and must not wait for other calls.
  using Completion = std::function<void(CallResult&&)>;

  // Asynchronous call; 'done' receives the result. Never throws.
  void call_async(std::string_view method, std::span<const std::uint8_t> request,
                  std::chrono::milliseconds timeout, Completion done,
                  const std::optional<protocol::Context>& context = std::nullopt,
                  std::shared_ptr<CancelTarget> cancel = nullptr);

  // True when the server announced that it understands Cancel frames.
  bool server_cancels() const;

  // One-way call: no reply. Returns ICP_OK once queued, or an error status.
  int notify(std::string_view method, std::span<const std::uint8_t> request, std::string* error = nullptr,
             const std::optional<protocol::Context>& context = std::nullopt);

  // Events from the server (Phase 4). The handler runs on the connection's I/O strand,
  // once per Event frame, in order: it must return quickly. 'dropped' is the number of
  // earlier events of the topic the server dropped for this connection.
  using EventHandler = std::function<void(std::string topic, std::vector<std::uint8_t> data, std::uint64_t dropped)>;
  void set_event_handler(EventHandler handler);
  // Runs once when the connection closes (at once if it already has), on the thread that
  // noticed. Used to reconnect subscriptions.
  void set_closed_handler(std::function<void()> handler);

  // Closes the connection; waiting calls return ICP_ERR_DISCONNECTED. Idempotent.
  void close();

  bool is_open() const;
  const std::string& peer() const { return peer_; }

 private:
  using Promise = std::promise<CallResult>;
  using Timer = asio::steady_timer;

  struct Pending {
    Completion done;
    std::shared_ptr<Timer> timer;   // asynchronous calls with a timeout only
    std::string method;
    std::shared_ptr<CancelTarget> target;   // calls made in a cancellable chain
    std::uint64_t token = 0;                // the canceller registered with 'target'
  };
  // Stops the timer and unregisters the canceller of a call taken out of pending_.
  static void release(Pending& pending);
  // The call was cancelled: completes it with ICP_ERR_CANCELLED and tells the server.
  void cancel_call(std::uint64_t id);

  // Registers and sends request 'id'. Returns false after completing 'done' with the
  // error that stopped it.
  bool start(std::uint64_t id, std::string_view method, std::span<const std::uint8_t> request, Completion& done,
             const std::optional<protocol::Context>& context, std::shared_ptr<Timer> timer,
             const std::shared_ptr<CancelTarget>& cancel);
  void on_timeout(std::uint64_t id, const std::string& method, std::chrono::milliseconds timeout);
  static void cancel(const std::shared_ptr<Timer>& timer);

  Client(std::shared_ptr<IoRuntime> runtime, ClientOptions options, std::string peer);

  void on_frame(protocol::Frame&& frame);
  void on_close(const std::string& reason);
  void fail_all(const std::string& reason);

  // Heartbeats: a timer on the session's strand checks the connection every 'period'.
  void start_heartbeat();
  void schedule_heartbeat();
  void on_heartbeat_tick();

  std::shared_ptr<IoRuntime> runtime_;   // first member: destroyed last
  ClientOptions options_;
  std::string peer_;
  std::shared_ptr<Session> session_;
  std::atomic<std::uint64_t> next_id_{1};

  mutable std::mutex mutex_;
  std::unordered_map<std::uint64_t, Pending> pending_;
  std::shared_ptr<Promise> handshake_;   // until the handshake reply arrives
  bool closed_ = false;
  std::string close_reason_;
  bool server_cancels_ = false;          // from the handshake reply
  EventHandler event_handler_;
  std::function<void()> closed_handler_;

  Heartbeat heartbeat_;                   // fixed at connect
  std::shared_ptr<Timer> heartbeat_timer_;   // set once, before connect returns
  Timer::clock_type::time_point last_ping_{};   // strand only
};

}  // namespace icp::transport
