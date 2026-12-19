// server.hpp - accepts connections, enforces the handshake and passes requests on.
//
// Every new connection must send a Handshake frame { v, token, name } within
// handshake_timeout. Wrong version or token: Error frame, then close. After the
// handshake, Request and Event frames go to the request handler; Heartbeat frames are
// answered; anything else is a protocol error and closes the connection.
#pragma once

#include "transport/endpoint.hpp"
#include "transport/errors.hpp"
#include "transport/io_runtime.hpp"
#include "transport/session.hpp"
#include "transport/tls.hpp"

#include <asio/ip/tcp.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace icp::transport {

struct ServerOptions {
  std::string auth_token;                                     // "" = no token required
  std::uint32_t max_payload = protocol::kDefaultMaxPayload;
  std::chrono::milliseconds handshake_timeout{5000};
  std::string pipe_access;                                    // pipe://: from resolve_pipe_access
  std::shared_ptr<TlsContext> tls;                            // tls:// only, required there
};

class Server : public std::enable_shared_from_this<Server> {
 public:
  // Runs on the session's strand. The handler answers with session->send(...).
  // Gets Request, Event and Cancel frames.
  using RequestHandler = std::function<void(const std::shared_ptr<Session>&, protocol::Frame&&)>;
  // Runs on the session's strand once a session has closed.
  using ClosedHandler = std::function<void(const std::shared_ptr<Session>&)>;

  static std::shared_ptr<Server> create(Endpoint endpoint, ServerOptions options,
                                        std::shared_ptr<IoRuntime> runtime = IoRuntime::shared());
  ~Server();

  // Binds and starts accepting. Throws TransportError if the endpoint cannot be used.
  void start(RequestHandler handler, ClosedHandler on_closed = nullptr);

  // Stops accepting and closes all connections. Idempotent; safe from any thread.
  void stop();

  // The bound endpoint, with the actual port when started on port 0.
  Endpoint local_endpoint() const;

  std::size_t session_count() const;

  // The connections open now (a copy; for publishing events).
  std::vector<std::shared_ptr<Session>> sessions() const;

 private:
  Server(Endpoint endpoint, ServerOptions options, std::shared_ptr<IoRuntime> runtime);

  struct Impl;
  void accept_next();
  void accept_next_pipe();
  void start_tls(asio::ip::tcp::socket socket, std::string peer);
  void on_session(std::shared_ptr<Session> session);
  void on_frame(const std::shared_ptr<Session>& session, protocol::Frame&& frame);

  std::shared_ptr<IoRuntime> runtime_;   // first member: destroyed last
  Endpoint endpoint_;
  ServerOptions options_;
  std::shared_ptr<Impl> impl_;   // shared: may outlive the server on its strand
  RequestHandler handler_;
  ClosedHandler on_closed_;
  mutable std::mutex mutex_;
  std::set<std::shared_ptr<Session>> sessions_;
  bool started_ = false;
  bool stopped_ = false;
};

}  // namespace icp::transport
