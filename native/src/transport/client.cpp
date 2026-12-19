// client.cpp - see client.hpp.

#include "client.hpp"

#include "rpc/call_context.hpp"
#include "transport/pipe.hpp"

#include <asio/connect.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/strand.hpp>

namespace icp::transport {

using asio::ip::tcp;
using protocol::Frame;
using protocol::FrameType;
using Clock = std::chrono::steady_clock;

namespace {

// Waits for a future until a deadline; a negative timeout waits forever.
template <typename T>
bool wait_until(std::future<T>& f, std::optional<Clock::time_point> deadline) {
  if (!deadline) {
    f.wait();
    return true;
  }
  return f.wait_until(*deadline) == std::future_status::ready;
}

std::optional<Clock::time_point> deadline_after(std::chrono::milliseconds timeout) {
  if (timeout.count() < 0) return std::nullopt;
  return Clock::now() + timeout;
}

CallResult error_result(int status, std::string message) {
  CallResult r;
  r.status = status;
  r.error = std::move(message);
  return r;
}

// Turns an Error frame payload into a result; unknown codes become ICP_ERR_REMOTE. An
// error that came through a chain of handlers shows it: "Inspect <- Detect: message".
CallResult from_error_frame(const Frame& frame) {
  protocol::ErrorInfo info;
  if (protocol::decode_error(frame.payload, info) != protocol::Error::None)
    return error_result(ICP_ERR_PROTOCOL, "malformed error reply");
  CallResult r = error_result(is_known_status(info.code) ? info.code : ICP_ERR_REMOTE,
                              rpc::render_error(info.message, info.chain));
  r.message = std::move(info.message);
  r.chain = std::move(info.chain);
  return r;
}

}  // namespace

namespace {

std::mutex g_heartbeat_mutex;
Heartbeat g_heartbeat;

}  // namespace

void set_default_heartbeat(Heartbeat heartbeat) {
  std::lock_guard lock(g_heartbeat_mutex);
  g_heartbeat = heartbeat;
}

Heartbeat default_heartbeat() {
  std::lock_guard lock(g_heartbeat_mutex);
  return g_heartbeat;
}

namespace {

// Opens a TCP connection within the deadline. Throws TransportError.
tcp::socket connect_socket(const Endpoint& endpoint, const std::string& target,
                           std::optional<Clock::time_point> deadline, IoRuntime& runtime) {
  std::error_code ec;
  tcp::resolver resolver(runtime.context());
  const auto results = resolver.resolve(endpoint.host, std::to_string(endpoint.port),
                                        tcp::resolver::numeric_service, ec);
  if (ec || results.empty())
    throw TransportError(ICP_ERR_INVALID_ARG, "cannot resolve '" + endpoint.host + "': " + ec.message());
  if (!endpoint.tls && require_tls())
    for (const auto& r : results)
      if (!r.endpoint().address().is_loopback())
        throw TransportError(ICP_ERR_INVALID_ARG, "cannot connect to " + target +
                                                      ": plain tcp:// to a network address is refused by "
                                                      "icp_set_require_tls; use tls://");

  auto socket = std::make_shared<tcp::socket>(asio::make_strand(runtime.context()));
  auto connected = std::make_shared<std::promise<std::error_code>>();
  auto connected_future = connected->get_future();
  asio::post(socket->get_executor(), [socket, results, connected] {
    asio::async_connect(*socket, results, [socket, connected](std::error_code e, const tcp::endpoint&) {
      connected->set_value(e);
    });
  });
  if (!wait_until(connected_future, deadline)) {
    asio::post(socket->get_executor(), [socket] {
      std::error_code ignored;
      socket->close(ignored);
    });
    connected_future.wait();   // the handler must finish before the socket goes away
    throw TransportError(ICP_ERR_TIMEOUT, "connect to " + target + " timed out");
  }
  if (const auto e = connected_future.get())
    throw TransportError(ICP_ERR_DISCONNECTED, "cannot connect to " + target + ": " + e.message());
  socket->set_option(tcp::no_delay(true), ec);
  return std::move(*socket);
}

// Runs the TLS handshake on a connected socket within the deadline and checks the server's
// name. Throws TransportError: ICP_ERR_AUTH when the server's certificate is not accepted.
std::shared_ptr<Session> connect_tls(tcp::socket socket, const Endpoint& endpoint, const std::string& target,
                                     std::optional<Clock::time_point> deadline, TlsContext& tls,
                                     std::uint32_t max_payload) {
  using TlsStream = asio::ssl::stream<tcp::socket>;
  tls.refresh_crl();
  auto stream = std::make_shared<TlsStream>(std::move(socket), tls.context());
  // Server Name Indication, for servers that pick a certificate by name.
  if (!endpoint.host.empty() && endpoint.host.find_first_not_of("0123456789.:") != std::string::npos)
    SSL_set_tlsext_host_name(stream->native_handle(), endpoint.host.c_str());

  auto done = std::make_shared<std::promise<std::error_code>>();
  auto future = done->get_future();
  asio::post(stream->get_executor(), [stream, done] {
    stream->async_handshake(asio::ssl::stream_base::client, [stream, done](std::error_code e) { done->set_value(e); });
  });
  if (!wait_until(future, deadline)) {
    asio::post(stream->get_executor(), [stream] {
      std::error_code ignored;
      stream->lowest_layer().close(ignored);
    });
    future.wait();
    throw TransportError(ICP_ERR_TIMEOUT, "TLS handshake with " + target + " timed out");
  }
  if (const auto e = future.get()) {
    const std::string problem = verify_problem(stream->native_handle());
    std::error_code ignored;
    stream->lowest_layer().close(ignored);
    throw TransportError(is_tls_error(e) ? ICP_ERR_AUTH : ICP_ERR_DISCONNECTED,
                         "TLS handshake with " + target + " failed: " + e.message() +
                             (problem.empty() ? std::string() : " (" + problem + ")"));
  }
  X509* cert = SSL_get1_peer_certificate(stream->native_handle());
  const std::vector<std::string> expected = tls.peers().empty() ? std::vector<std::string>{endpoint.host} : tls.peers();
  const bool accepted = certificate_matches(cert, expected);
  const std::string identity = certificate_identity(cert);
  if (accepted) warn_if_expiring(cert, target, identity);
  X509_free(cert);
  if (!accepted) {
    std::error_code ignored;
    stream->lowest_layer().close(ignored);
    std::string names;
    for (const auto& n : expected) names += (names.empty() ? "'" : ", '") + n + "'";
    throw TransportError(ICP_ERR_AUTH, "TLS: the certificate of " + target + " ('" + identity +
                                           "') is not issued to " + names);
  }
  auto session = std::make_shared<StreamSession<TlsStream>>(std::move(*stream), target, max_payload);
  session->identity = identity;
  return session;
}

}  // namespace

std::shared_ptr<Client> Client::connect(const Endpoint& endpoint, ClientOptions options,
                                        std::chrono::milliseconds timeout,
                                        std::shared_ptr<IoRuntime> runtime) {
  const auto deadline = deadline_after(timeout);
  const std::string target = endpoint.to_string();

  // 1. Open the stream.
  std::shared_ptr<Session> session;
  if (endpoint.kind == Endpoint::Kind::Pipe) {
#ifdef _WIN32
    session = std::make_shared<StreamSession<PipeStream>>(
        connect_pipe(runtime->context(), endpoint.pipe_name, deadline), target, options.max_payload);
#else
    throw TransportError(ICP_ERR_INVALID_ARG, "named pipes are only available on Windows: " + target);
#endif
  } else if (endpoint.tls) {
    if (!options.tls)
      throw TransportError(ICP_ERR_INVALID_ARG, "connecting to a tls:// endpoint needs a TLS configuration: " + target);
    session = connect_tls(connect_socket(endpoint, target, deadline, *runtime), endpoint, target, deadline,
                          *options.tls, options.max_payload);
  } else {
    session = std::make_shared<StreamSession<tcp::socket>>(connect_socket(endpoint, target, deadline, *runtime),
                                                           target, options.max_payload);
  }

  auto client = std::shared_ptr<Client>(new Client(runtime, std::move(options), target));
  client->session_ = std::move(session);
  client->heartbeat_ = client->options_.heartbeat.value_or(default_heartbeat());
  // 2. Start the session and perform the handshake.
  client->handshake_ = std::make_shared<Promise>();
  auto handshake_future = client->handshake_->get_future();

  std::weak_ptr<Client> weak = client;
  client->session_->start(
      [weak](const std::shared_ptr<Session>&, Frame&& frame) {
        if (auto self = weak.lock()) self->on_frame(std::move(frame));
      },
      [weak](const std::shared_ptr<Session>&, const std::string& reason) {
        if (auto self = weak.lock()) self->on_close(reason);
      });

  Frame hello;
  hello.type = FrameType::Handshake;
  protocol::Hello hello_payload{protocol::kVersion, client->options_.auth_token, client->options_.name};
  if (client->heartbeat_.enabled())
    hello_payload.heartbeat_ms = static_cast<std::uint32_t>(client->heartbeat_.timeout.count());
  hello_payload.client_id = client->options_.client_id;
  hello_payload.events = client->options_.events;
  hello.payload = protocol::encode_hello(hello_payload);
  client->session_->send(hello);

  if (!wait_until(handshake_future, deadline)) {
    client->close();
    throw TransportError(ICP_ERR_TIMEOUT, "handshake with " + target + " timed out");
  }
  CallResult result = handshake_future.get();
  if (result.status != ICP_OK) {
    client->close();
    throw TransportError(result.status, "handshake with " + target + " failed: " + result.error);
  }
  client->start_heartbeat();
  return client;
}

void Client::start_heartbeat() {
  if (!heartbeat_.enabled()) return;
  {
    std::lock_guard lock(mutex_);
    if (closed_) return;
    heartbeat_timer_ = std::make_shared<Timer>(session_->executor());
  }
  asio::post(heartbeat_timer_->get_executor(), [weak = weak_from_this()] {
    if (auto self = weak.lock()) self->schedule_heartbeat();
  });
}

void Client::schedule_heartbeat() {
  // Check often enough to find a silent peer soon after 'timeout', and to send a
  // heartbeat soon after 'interval'.
  const auto period = std::max(std::chrono::milliseconds(1), std::min(heartbeat_.interval, heartbeat_.timeout / 4));
  auto timer = heartbeat_timer_;
  timer->expires_after(period);
  timer->async_wait([weak = weak_from_this(), timer](std::error_code ec) {
    if (ec) return;   // cancelled: the client closed
    if (auto self = weak.lock()) self->on_heartbeat_tick();
  });
}

void Client::on_heartbeat_tick() {
  if (!session_->is_open()) return;
  const auto now = Timer::clock_type::now();
  const auto silence = now - session_->last_receive();
  if (silence >= heartbeat_.timeout) {
    // The peer, or the network to it, is gone: fail the waiting calls now instead of
    // letting each wait for its own timeout.
    session_->close("no reply or heartbeat from " + peer_ + " within " +
                    std::to_string(heartbeat_.timeout.count()) + " ms");
    return;
  }
  // Send when either direction has been quiet: received silence asks the server for a
  // sign of life, sent silence keeps the server from closing this connection.
  const bool quiet = silence >= heartbeat_.interval || now - session_->last_send() >= heartbeat_.interval;
  if (quiet && now - last_ping_ >= heartbeat_.interval) {
    Frame ping;
    ping.type = FrameType::Heartbeat;
    session_->send(ping);
    last_ping_ = now;
  }
  schedule_heartbeat();
}

Client::Client(std::shared_ptr<IoRuntime> runtime, ClientOptions options, std::string peer)
    : runtime_(std::move(runtime)), options_(std::move(options)), peer_(std::move(peer)) {}

Client::~Client() { close(); }

void Client::on_frame(Frame&& frame) {
  std::shared_ptr<Promise> promise;
  CallResult result;

  std::unique_lock lock(mutex_);
  if (handshake_) {
    promise = std::move(handshake_);
    if (frame.type == FrameType::Handshake) {
      protocol::Hello hello;
      if (protocol::decode_hello(frame.payload, hello) != protocol::Error::None || hello.version != protocol::kVersion)
        result = error_result(ICP_ERR_PROTOCOL, "unsupported handshake reply");
      else
        server_cancels_ = hello.cancel;
    } else if (frame.type == FrameType::Error) {
      result = from_error_frame(frame);
    } else {
      result = error_result(ICP_ERR_PROTOCOL, "handshake reply expected");
    }
    lock.unlock();
    promise->set_value(std::move(result));
    return;
  }

  switch (frame.type) {
    case FrameType::Response:
    case FrameType::Error: {
      if (frame.request_id == 0) {   // connection-level error from the server
        lock.unlock();
        const CallResult err = from_error_frame(frame);
        session_->close("server error: " + err.error);
        return;
      }
      const auto it = pending_.find(frame.request_id);
      if (it == pending_.end()) return;   // late reply after a timeout
      Pending pending = std::move(it->second);
      pending_.erase(it);
      lock.unlock();
      release(pending);
      if (frame.type == FrameType::Response) {
        result.payload = std::move(frame.payload);
        pending.done(std::move(result));
      } else {
        pending.done(from_error_frame(frame));
      }
      return;
    }
    case FrameType::Event: {
      EventHandler handler = event_handler_;
      lock.unlock();
      if (handler) handler(std::move(frame.method), std::move(frame.payload), frame.request_id);
      return;
    }
    default:
      return;   // heartbeat replies need nothing; calls from the server: later phases
  }
}

void Client::set_event_handler(EventHandler handler) {
  std::lock_guard lock(mutex_);
  event_handler_ = std::move(handler);
}

void Client::set_closed_handler(std::function<void()> handler) {
  {
    std::lock_guard lock(mutex_);
    if (!closed_) {
      closed_handler_ = std::move(handler);
      return;
    }
  }
  if (handler) handler();
}

void Client::on_close(const std::string& reason) {
  fail_all("connection closed: " + reason);
  std::shared_ptr<Timer> timer;
  std::function<void()> closed;
  {
    std::lock_guard lock(mutex_);
    timer = heartbeat_timer_;
    closed = std::move(closed_handler_);
  }
  cancel(timer);
  if (closed) closed();
}

void Client::fail_all(const std::string& reason) {
  std::unordered_map<std::uint64_t, Pending> pending;
  std::shared_ptr<Promise> handshake;
  {
    std::lock_guard lock(mutex_);
    if (!closed_) {
      closed_ = true;
      close_reason_ = reason;
    }
    pending.swap(pending_);
    handshake = std::move(handshake_);
  }
  for (auto& [id, p] : pending) {
    release(p);
    try {
      p.done(error_result(ICP_ERR_DISCONNECTED, reason));
    } catch (...) {
      // A completion reports its own errors; the others must still run.
    }
  }
  // A TLS error before the handshake reply: the server refused this side's certificate
  // (TLS 1.3 servers check it after the client has finished its part of the handshake).
  if (handshake)
    handshake->set_value(error_result(session_ && session_->tls_failed() ? ICP_ERR_AUTH : ICP_ERR_DISCONNECTED, reason));
}

bool Client::start(std::uint64_t id, std::string_view method, std::span<const std::uint8_t> request,
                   Completion& done, const std::optional<protocol::Context>& context, std::shared_ptr<Timer> timer,
                   const std::shared_ptr<CancelTarget>& cancel) {
  Frame frame;
  frame.type = FrameType::Request;
  frame.request_id = id;
  frame.method = std::string(method);
  frame.context = context;
  frame.payload.assign(request.begin(), request.end());

  Session::Buffer bytes;
  try {
    bytes = std::make_shared<const std::vector<std::uint8_t>>(protocol::encode(frame, options_.max_payload));
  } catch (const std::invalid_argument& ex) {
    done(error_result(ICP_ERR_INVALID_ARG, ex.what()));
    return false;
  }
  {
    std::unique_lock lock(mutex_);
    if (closed_) {
      const std::string reason = close_reason_;
      lock.unlock();
      done(error_result(ICP_ERR_DISCONNECTED, reason));
      return false;
    }
    pending_.emplace(frame.request_id, Pending{std::move(done), std::move(timer), frame.method, nullptr, 0});
  }
  session_->send_bytes(std::move(bytes));
  if (cancel) {
    // Registered after sending, so a Cancel frame never overtakes its request.
    std::weak_ptr<Client> weak = weak_from_this();
    const std::uint64_t token = cancel->add_canceller([weak, id] {
      if (auto self = weak.lock()) self->cancel_call(id);
    });
    if (token) {
      bool done_meanwhile = false;
      {
        std::lock_guard lock(mutex_);
        if (const auto it = pending_.find(id); it != pending_.end()) {
          it->second.target = cancel;
          it->second.token = token;
        } else {
          done_meanwhile = true;
        }
      }
      if (done_meanwhile) cancel->remove_canceller(token);
    }
  }
  return true;
}

void Client::release(Pending& pending) {
  cancel(pending.timer);
  if (pending.target && pending.token) pending.target->remove_canceller(pending.token);
}

void Client::cancel_call(std::uint64_t id) {
  Pending pending;
  bool tell_server = false;
  {
    std::lock_guard lock(mutex_);
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;   // completed meanwhile
    pending = std::move(it->second);
    pending_.erase(it);
    tell_server = server_cancels_ && !closed_;
  }
  release(pending);
  if (tell_server) {
    try {
      Frame frame;
      frame.type = FrameType::Cancel;
      frame.request_id = id;
      session_->send(frame);
    } catch (...) {
      // The call is cancelled here either way.
    }
  }
  pending.done(error_result(ICP_ERR_CANCELLED, "the call to '" + pending.method + "' on " + peer_ + " was cancelled"));
}

bool Client::server_cancels() const {
  std::lock_guard lock(mutex_);
  return server_cancels_;
}

CallResult Client::call(std::string_view method, std::span<const std::uint8_t> request,
                        std::chrono::milliseconds timeout, const std::optional<protocol::Context>& context,
                        std::shared_ptr<CancelTarget> cancel) {
  try {
    auto promise = std::make_shared<Promise>();
    auto future = promise->get_future();
    Completion done = [promise](CallResult&& r) { promise->set_value(std::move(r)); };
    const std::uint64_t id = next_id_++;
    if (start(id, method, request, done, context, nullptr, cancel) && !wait_until(future, deadline_after(timeout))) {
      std::optional<Pending> timed_out;
      {
        std::lock_guard lock(mutex_);
        if (const auto it = pending_.find(id); it != pending_.end()) {
          timed_out = std::move(it->second);
          pending_.erase(it);
        }
      }
      if (timed_out) {
        release(*timed_out);
        return error_result(ICP_ERR_TIMEOUT, "no reply to '" + std::string(method) + "' from " + peer_ +
                                                 " within " + std::to_string(timeout.count()) + " ms");
      }
      // The reply arrived while timing out: use it.
    }
    return future.get();
  } catch (const std::exception& ex) {
    return error_result(ICP_ERR_INTERNAL, ex.what());
  }
}

void Client::call_async(std::string_view method, std::span<const std::uint8_t> request,
                        std::chrono::milliseconds timeout, Completion done,
                        const std::optional<protocol::Context>& context, std::shared_ptr<CancelTarget> cancel) {
  try {
    const std::uint64_t id = next_id_++;
    std::shared_ptr<Timer> timer;
    if (timeout.count() >= 0) {
      // The timer is used only on its strand. It is started before the request is sent,
      // so a cancel posted by the reply always comes after the start.
      timer = std::make_shared<Timer>(asio::make_strand(runtime_->context()));
      std::weak_ptr<Client> weak = weak_from_this();
      asio::post(timer->get_executor(), [weak, timer, id, timeout, name = std::string(method)] {
        timer->expires_after(timeout);
        timer->async_wait([weak, id, timeout, name](std::error_code ec) {
          if (ec) return;   // cancelled: the call completed
          if (auto self = weak.lock()) self->on_timeout(id, name, timeout);
        });
      });
    }
    if (!start(id, method, request, done, context, timer, cancel)) Client::cancel(timer);
  } catch (const std::exception& ex) {
    if (done) done(error_result(ICP_ERR_INTERNAL, ex.what()));
  }
}

void Client::on_timeout(std::uint64_t id, const std::string& method, std::chrono::milliseconds timeout) {
  Pending pending;
  {
    std::lock_guard lock(mutex_);
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;   // completed meanwhile
    pending = std::move(it->second);
    pending_.erase(it);
  }
  release(pending);
  auto& done = pending.done;
  done(error_result(ICP_ERR_TIMEOUT, "no reply to '" + method + "' from " + peer_ + " within " +
                                         std::to_string(timeout.count()) + " ms"));
}

void Client::cancel(const std::shared_ptr<Timer>& timer) {
  if (!timer) return;
  asio::post(timer->get_executor(), [timer] { timer->cancel(); });
}

int Client::notify(std::string_view method, std::span<const std::uint8_t> request, std::string* error,
                   const std::optional<protocol::Context>& context) {
  Frame frame;
  frame.type = FrameType::Request;
  frame.flags = protocol::FrameFlags::NoReply;
  frame.method = std::string(method);
  frame.context = context;
  frame.payload.assign(request.begin(), request.end());
  {
    std::lock_guard lock(mutex_);
    if (closed_) {
      if (error) *error = close_reason_;
      return ICP_ERR_DISCONNECTED;
    }
  }
  try {
    session_->send(frame);
    return ICP_OK;
  } catch (const std::invalid_argument& ex) {
    if (error) *error = ex.what();
    return ICP_ERR_INVALID_ARG;
  }
}

void Client::close() {
  fail_all("client closed");
  if (session_) session_->close("client closed");
}

bool Client::is_open() const {
  std::lock_guard lock(mutex_);
  return !closed_ && session_ && session_->is_open();
}

}  // namespace icp::transport
