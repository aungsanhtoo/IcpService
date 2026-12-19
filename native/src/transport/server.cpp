// server.cpp - see server.hpp.

#include "server.hpp"

#include "transport/log.hpp"
#include "transport/pipe.hpp"

#include <asio/ip/tcp.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>

#include <future>

namespace icp::transport {

using asio::ip::tcp;
using protocol::Frame;
using protocol::FrameType;

namespace {

// Compares two tokens in time independent of where they differ.
bool token_equal(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  unsigned char diff = 0;
  for (std::size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  return diff == 0;
}

Frame error_frame(std::uint64_t request_id, int code, std::string message) {
  Frame f;
  f.type = FrameType::Error;
  f.request_id = request_id;
  f.payload = protocol::encode_error({code, std::move(message), {}});
  return f;
}

// Closes the session once the client has sent nothing for 'limit': the client promised
// heartbeats within that time in its handshake. Runs on the session's strand.
void watch_silence(const std::shared_ptr<asio::steady_timer>& timer, std::weak_ptr<Session> weak,
                   std::chrono::milliseconds limit) {
  const auto period = std::max(std::chrono::milliseconds(1), limit / 4);
  timer->expires_after(period);
  timer->async_wait([timer, weak, limit](std::error_code ec) {
    if (ec) return;
    const auto session = weak.lock();
    if (!session || !session->is_open()) return;
    if (Session::Clock::now() - session->last_receive() >= limit)
      return session->close("no request or heartbeat from the client within " + std::to_string(limit.count()) + " ms");
    watch_silence(timer, weak, limit);
  });
}

}  // namespace

struct Server::Impl {
  explicit Impl(asio::io_context& io) : acceptor(asio::make_strand(io)) {}

  // On the acceptor's strand: no accept is in flight afterwards.
  void close_listeners() {
    std::error_code ignored;
    acceptor.close(ignored);
#ifdef _WIN32
    if (pipe) pipe->close();
#endif
  }

  tcp::acceptor acceptor;   // its strand also serializes the pipe listener
#ifdef _WIN32
  std::shared_ptr<PipeListener> pipe;
#endif
};

std::shared_ptr<Server> Server::create(Endpoint endpoint, ServerOptions options,
                                       std::shared_ptr<IoRuntime> runtime) {
  return std::shared_ptr<Server>(new Server(std::move(endpoint), std::move(options), std::move(runtime)));
}

Server::Server(Endpoint endpoint, ServerOptions options, std::shared_ptr<IoRuntime> runtime)
    : runtime_(std::move(runtime)),
      endpoint_(std::move(endpoint)),
      options_(std::move(options)),
      impl_(std::make_shared<Impl>(runtime_->context())) {}

Server::~Server() { stop(); }

void Server::start(RequestHandler handler, ClosedHandler on_closed) {
#ifndef _WIN32
  if (endpoint_.kind == Endpoint::Kind::Pipe)
    throw TransportError(ICP_ERR_INVALID_ARG, "named pipes are only available on Windows: " + endpoint_.to_string());
#endif
  {
    std::lock_guard lock(mutex_);
    if (started_ || stopped_) throw TransportError(ICP_ERR_STATE, "server already started or stopped");
    started_ = true;
  }
  handler_ = std::move(handler);
  on_closed_ = std::move(on_closed);

#ifdef _WIN32
  if (endpoint_.kind == Endpoint::Kind::Pipe) {
    impl_->pipe = PipeListener::create(runtime_->context(), impl_->acceptor.get_executor(), endpoint_.pipe_name,
                                      options_.pipe_access);
    try {
      impl_->pipe->open();
    } catch (...) {
      std::lock_guard lock(mutex_);
      started_ = false;   // may be retried, like a TCP port in use
      throw;
    }
    asio::post(impl_->acceptor.get_executor(), [self = shared_from_this()] { self->accept_next_pipe(); });
    return;
  }
#endif

  if (endpoint_.tls && !options_.tls)
    throw TransportError(ICP_ERR_INVALID_ARG, "a tls:// server needs a TLS configuration: " + endpoint_.to_string());
  if (!endpoint_.tls && options_.tls)
    throw TransportError(ICP_ERR_INVALID_ARG, "a TLS configuration needs a tls:// endpoint, not " + endpoint_.to_string());

  std::error_code ec;
  tcp::resolver resolver(runtime_->context());
  const auto results = resolver.resolve(endpoint_.host, std::to_string(endpoint_.port),
                                        tcp::resolver::passive | tcp::resolver::numeric_service, ec);
  if (ec || results.empty())
    throw TransportError(ICP_ERR_INVALID_ARG, "cannot resolve '" + endpoint_.host + "': " + ec.message());

  auto& acceptor = impl_->acceptor;
  const tcp::endpoint bind_to = results.begin()->endpoint();
  if (!endpoint_.tls && require_tls() && !bind_to.address().is_loopback())
    throw TransportError(ICP_ERR_INVALID_ARG, "cannot listen on " + endpoint_.to_string() +
                                                  ": plain tcp:// on a network address is refused by "
                                                  "icp_set_require_tls; use tls://, or 127.0.0.1 for this PC only");
  acceptor.open(bind_to.protocol(), ec);
#ifdef _WIN32
  // Keep other processes from binding the same port (no SO_REUSEADDR hijacking).
  if (!ec) acceptor.set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
#else
  if (!ec) acceptor.set_option(tcp::acceptor::reuse_address(true), ec);
#endif
  if (!ec) acceptor.bind(bind_to, ec);
  if (!ec) acceptor.listen(asio::socket_base::max_listen_connections, ec);
  if (ec) {
    std::error_code ignored;
    acceptor.close(ignored);
    throw TransportError(ICP_ERR_INVALID_ARG, "cannot listen on " + endpoint_.to_string() + ": " + ec.message());
  }
  const auto local = acceptor.local_endpoint(ec);
  endpoint_.host = local.address().to_string();
  endpoint_.port = local.port();
  if (!endpoint_.tls && !local.address().is_loopback())
    log(ICP_LOG_WARN, "server " + endpoint_.to_string() + " accepts connections from the network without "
                      "encryption; use tls:// between PCs");

  asio::post(acceptor.get_executor(), [self = shared_from_this()] { self->accept_next(); });
}

void Server::accept_next() {
  impl_->acceptor.async_accept(asio::make_strand(runtime_->context()),
                               [weak = weak_from_this()](std::error_code ec, tcp::socket socket) {
    auto self = weak.lock();
    if (!self) return;
    if (ec == asio::error::operation_aborted || !self->impl_->acceptor.is_open()) return;
    if (!ec) {
      std::error_code ignored;
      socket.set_option(tcp::no_delay(true), ignored);
      const auto remote = socket.remote_endpoint(ignored);
      const std::string peer = Endpoint{Endpoint::Kind::Tcp, remote.address().to_string(), remote.port(), {},
                                        self->endpoint_.tls}.to_string();
      if (self->endpoint_.tls)
        self->start_tls(std::move(socket), peer);
      else
        self->on_session(std::make_shared<StreamSession<tcp::socket>>(std::move(socket), peer,
                                                                      self->options_.max_payload));
    }
    self->accept_next();   // keep accepting after a failed accept too
  });
}

void Server::start_tls(tcp::socket socket, std::string peer) {
  using TlsStream = asio::ssl::stream<tcp::socket>;
  options_.tls->refresh_crl();
  auto stream = std::make_shared<TlsStream>(std::move(socket), options_.tls->context());
  // On the connection's strand: the handshake and its timer must not race.
  asio::post(stream->get_executor(), [weak = weak_from_this(), stream, peer = std::move(peer),
                                      tls = options_.tls, limit = options_.handshake_timeout]() mutable {
    auto timer = std::make_shared<asio::steady_timer>(stream->get_executor(), limit);
    timer->async_wait([stream](std::error_code ec) {
      if (ec) return;   // the handshake finished first
      std::error_code ignored;
      stream->lowest_layer().close(ignored);
    });
    stream->async_handshake(asio::ssl::stream_base::server,
                            [weak, stream, timer, peer = std::move(peer), tls](std::error_code ec) mutable {
      timer->cancel();
      auto self = weak.lock();
      if (!self) return;
      if (ec) {
        const std::string problem = verify_problem(stream->native_handle());
        audit(ICP_LOG_WARN, "refused", peer, {}, {},
              "TLS handshake failed: " +
                  (ec == asio::error::operation_aborted ? std::string("timed out") : ec.message()) +
                  (problem.empty() ? std::string() : " (" + problem + ")"));
        std::error_code ignored;
        stream->lowest_layer().close(ignored);
        return;
      }
      X509* cert = SSL_get1_peer_certificate(stream->native_handle());
      const std::string identity = certificate_identity(cert);
      const bool allowed = tls->peers().empty() || certificate_matches(cert, tls->peers());
      if (allowed) warn_if_expiring(cert, peer, identity);
      X509_free(cert);
      auto session = std::make_shared<StreamSession<TlsStream>>(std::move(*stream), peer, self->options_.max_payload);
      session->identity = identity;
      if (!allowed) {
        // Answered with ICP_ERR_AUTH at the handshake, so the client learns why.
        session->refusal = "certificate '" + identity + "' is not allowed by this server";
      }
      self->on_session(std::move(session));
    });
  });
}

void Server::accept_next_pipe() {
#ifdef _WIN32
  impl_->pipe->async_accept([weak = weak_from_this()](std::error_code ec, std::optional<PipeStream> stream,
                                                      std::string peer) {
    auto self = weak.lock();
    if (!self) return;
    if (ec == asio::error::operation_aborted || !self->impl_->pipe->is_open()) return;
    if (!ec) {
      auto session = std::make_shared<StreamSession<PipeStream>>(std::move(*stream), std::move(peer),
                                                                 self->options_.max_payload);
      // The handle stays open while the session reads, which is when 'identify' runs.
      session->identify = [handle = session->stream().native_handle()] { return pipe_client_account(handle); };
      self->on_session(std::move(session));
      return self->accept_next_pipe();
    }
    // A client that left during connect, or no new instance could be created: try again
    // shortly instead of spinning.
    auto timer = std::make_shared<asio::steady_timer>(self->impl_->acceptor.get_executor(), std::chrono::milliseconds(20));
    timer->async_wait([timer, weak](std::error_code) {
      if (auto s = weak.lock(); s && s->impl_->pipe->is_open()) s->accept_next_pipe();
    });
  });
#endif
}

void Server::on_session(std::shared_ptr<Session> session) {
  {
    std::lock_guard lock(mutex_);
    if (stopped_) {
      session->close("server stopped");
      return;
    }
    sessions_.insert(session);
  }

  // Close connections that do not complete the handshake in time.
  auto timer = std::make_shared<asio::steady_timer>(session->executor(), options_.handshake_timeout);
  timer->async_wait([timer, weak = std::weak_ptr<Session>(session)](std::error_code ec) {
    if (ec) return;
    if (auto s = weak.lock(); s && !s->authenticated) {
      audit(ICP_LOG_WARN, "refused", s->peer(), s->identity, {}, "no handshake in time");
      s->close("handshake timeout");
    }
  });

  std::weak_ptr<Server> weak = weak_from_this();
  session->start(
      [weak](const std::shared_ptr<Session>& s, Frame&& frame) {
        if (auto self = weak.lock()) self->on_frame(s, std::move(frame));
      },
      [weak](const std::shared_ptr<Session>& s, const std::string&) {
        if (auto self = weak.lock()) {
          {
            std::lock_guard lock(self->mutex_);
            self->sessions_.erase(s);
          }
          if (s->authenticated) audit(ICP_LOG_INFO, "disconnect", s->peer(), s->identity);
          if (self->on_closed_) self->on_closed_(s);
        }
      });
}

void Server::on_frame(const std::shared_ptr<Session>& session, Frame&& frame) {
  if (!session->authenticated) {
    if (frame.type != FrameType::Handshake)
      return session->send(error_frame(0, ICP_ERR_PROTOCOL, "handshake expected"), true);
    protocol::Hello hello;
    if (protocol::decode_hello(frame.payload, hello) != protocol::Error::None)
      return session->send(error_frame(0, ICP_ERR_PROTOCOL, "malformed handshake"), true);
    if (hello.version != protocol::kVersion)
      return session->send(error_frame(0, ICP_ERR_PROTOCOL,
                                       "unsupported protocol version " + std::to_string(hello.version)),
                           true);
    if (session->identify) {
      session->identity = session->identify();
      session->identify = nullptr;
    }
    if (!session->refusal.empty()) {
      audit(ICP_LOG_WARN, "refused", session->peer(), session->identity, {}, session->refusal);
      return session->send(error_frame(0, ICP_ERR_AUTH, session->refusal), true);
    }
    if (!token_equal(hello.token, options_.auth_token)) {
      audit(ICP_LOG_WARN, "refused", session->peer(), session->identity, {}, "invalid auth token");
      return session->send(error_frame(0, ICP_ERR_AUTH, "invalid auth token"), true);
    }

    session->client_id = hello.client_id;
    session->events = hello.events;
    session->authenticated = true;
    audit(ICP_LOG_INFO, "connect", session->peer(), session->identity);
    if (hello.heartbeat_ms > 0)
      watch_silence(std::make_shared<asio::steady_timer>(session->executor()), session,
                    std::chrono::milliseconds(hello.heartbeat_ms));
    Frame reply;
    reply.type = FrameType::Handshake;
    protocol::Hello answer;
    answer.cancel = true;   // this server understands Cancel frames
    reply.payload = protocol::encode_hello(answer);
    return session->send(reply);
  }

  switch (frame.type) {
    case FrameType::Request:
    case FrameType::Event:
    case FrameType::Cancel:
      if (handler_) handler_(session, std::move(frame));
      return;
    case FrameType::Heartbeat: {
      Frame pong;
      pong.type = FrameType::Heartbeat;
      return session->send(pong);
    }
    default:
      return session->send(error_frame(0, ICP_ERR_PROTOCOL, "unexpected frame type from client"), true);
  }
}

void Server::stop() {
  std::set<std::shared_ptr<Session>> sessions;
  {
    std::lock_guard lock(mutex_);
    if (stopped_) return;
    stopped_ = true;
    sessions.swap(sessions_);
  }
  // Close the acceptor on its strand and wait, so no accept is in flight afterwards.
  auto& acceptor = impl_->acceptor;
  if (runtime_->in_io_thread()) {
    // Waiting here could block the only thread that runs the strand: post instead.
    // The posted function keeps the listeners alive until it runs (also when called
    // from the destructor).
    asio::post(acceptor.get_executor(), [impl = impl_] { impl->close_listeners(); });
  } else {
    std::promise<void> done;
    asio::post(acceptor.get_executor(), [impl = impl_, &done] {
      impl->close_listeners();
      done.set_value();
    });
    done.get_future().wait();
  }
  for (const auto& s : sessions) s->close("server stopped");
}

Endpoint Server::local_endpoint() const { return endpoint_; }

std::size_t Server::session_count() const {
  std::lock_guard lock(mutex_);
  return sessions_.size();
}

std::vector<std::shared_ptr<Session>> Server::sessions() const {
  std::lock_guard lock(mutex_);
  return {sessions_.begin(), sessions_.end()};
}

}  // namespace icp::transport
