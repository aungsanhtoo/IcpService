// server.cpp - see server.hpp.

#include "rpc/server.hpp"

#include "protocol/frame.hpp"
#include "rpc/call_context.hpp"
#include "rpc/msgpack_scan.hpp"
#include "rpc/objects.hpp"
#include "rpc/worker_pool.hpp"
#include "transport/errors.hpp"
#include "transport/log.hpp"
#include "transport/server.hpp"
#ifdef _WIN32
#include "transport/pipe.hpp"
#endif

#include <atomic>
#include <cstdio>
#include <map>
#include <shared_mutex>
#include <unordered_map>

namespace icp::rpc {

using protocol::Frame;
using protocol::FrameType;
using transport::Session;
using transport::TransportError;

namespace {

void send_error(const std::shared_ptr<Session>& session, std::uint64_t request_id, int code,
                std::string message, std::vector<std::string> chain = {}) {
  Frame f;
  f.type = FrameType::Error;
  f.request_id = request_id;
  f.payload = protocol::encode_error({code, std::move(message), std::move(chain)});
  session->send(f);
}

// The error a handler reported. When it passes on the error of a call it made, the
// reply names every method the error came through (a chain of one is not sent).
void send_handler_error(const std::shared_ptr<Session>& session, std::uint64_t id, const std::string& method,
                        const CallScope* scope, std::string text) {
  HandlerError e = handler_error(scope, method, std::move(text));
  if (e.chain.size() < 2) e.chain.clear();
  send_error(session, id, e.code, std::move(e.message), std::move(e.chain));
}

std::string hex(std::uint64_t v) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(v));
  return buf;
}

// Checks a typed request against its method. Returns "" if it may be dispatched.
std::string check_typed(const TypedMethod& m, std::span<const std::uint8_t> payload) {
  TypedRequest request;
  std::string error;
  if (!scan_typed_request(payload, request, error)) return "'" + m.method + "': " + error;
  if (request.signature != m.signature)
    return "signature mismatch for '" + m.method + "' version " + std::to_string(m.version) +
           ": caller and server use different definitions of the method (caller " +
           hex(request.signature) + ", server " + hex(m.signature) + ")";
  if (request.arg_count < m.min_args || request.arg_count > m.max_args) {
    const std::string expected = m.min_args == m.max_args
                                     ? std::to_string(m.min_args)
                                     : std::to_string(m.min_args) + " to " + std::to_string(m.max_args);
    return "'" + m.method + "' expects " + expected + " argument(s), got " + std::to_string(request.arg_count);
  }
  return {};
}

// The objects exported through a reply that ended in an error, or that nobody receives,
// are freed again: no client would ever know their IDs.
void discard_exports(icp_reply& reply, int status, bool reply_wanted) {
  if (reply.exported.empty() || !reply.objects) return;
  const bool failed = reply.state == icp_reply::State::Error ||
                      (reply.state == icp_reply::State::Empty && status != ICP_OK);
  if (reply_wanted && !failed) return;
  for (const std::uint64_t id : reply.exported) reply.objects->remove(id);
  reply.exported.clear();
}

// Sends the reply a handler wrote; 'status' is what the handler returned.
void send_reply(const std::shared_ptr<Session>& session, std::uint64_t id, const std::string& method_name,
                icp_reply& reply, int status) {
  switch (reply.state) {
    case icp_reply::State::Deferred:
      return;   // sent when the application finishes it
    case icp_reply::State::Error:
      return send_handler_error(session, id, method_name, reply.scope.get(), std::move(reply.error));
    case icp_reply::State::Empty:
      if (status != ICP_OK)
        return send_error(session, id, deadline_passed(reply.scope.get()) ? ICP_ERR_TIMEOUT : ICP_ERR_REMOTE,
                          "handler for '" + method_name + "' failed with status " + std::to_string(status));
      [[fallthrough]];
    case icp_reply::State::Result: {
      Frame response;
      response.type = FrameType::Response;
      response.request_id = id;
      response.payload = std::move(reply.payload);
      return session->send(response);
    }
  }
}

// Runs one handler on a worker thread and sends its reply.
// 'scope' was made when the request arrived, so time spent waiting for a worker counts
// against its deadline.
void run_handler(const std::shared_ptr<Session>& session, const Method& method, const Frame& request,
                 const std::shared_ptr<CallScope>& scope, bool reply_wanted,
                 const std::shared_ptr<transport::IoRuntime>& runtime, const std::shared_ptr<ObjectTable>& objects) {
  const std::uint64_t id = request.request_id;
  if (method.typed) {
    if (std::string error = check_typed(*method.typed, request.payload); !error.empty()) {
      if (reply_wanted) send_error(session, id, ICP_ERR_PROTOCOL, std::move(error));
      return;
    }
  }

  // The request's place in a call chain: refused when it is too deep or too late, and
  // current on this thread while the handler runs, so the calls it makes carry it on.
  // The request is answered when this returns, unless the handler deferred its reply
  // (then finish_deferred finishes the scope).
  struct FinishScope {
    CallScope& scope;
    const icp_reply* reply = nullptr;
    ~FinishScope() {
      if (!reply || reply->state != icp_reply::State::Deferred) scope.finish();
    }
  } finish{*scope};
  {
    std::string error;
    if (const int status = check_request(*scope, error); status != ICP_OK) {
      if (reply_wanted) send_error(session, id, status, std::move(error));
      return;
    }
    if (scope->cancel_requested()) {   // cancelled while it waited for a worker
      if (reply_wanted) send_error(session, id, ICP_ERR_CANCELLED, "'" + method.name + "' was cancelled before it started");
      return;
    }
  }
  ScopeGuard current(scope);

  icp_reply reply;
  finish.reply = &reply;
  reply.scope = scope;
  reply.max_payload = session->max_payload();
  reply.session = &session;
  reply.request_id = id;
  reply.reply_wanted = reply_wanted;
  reply.method = &method.name;
  reply.keep_alive = runtime;   // copied into a deferred reply
  reply.objects = objects;
  int status = ICP_ERR_INTERNAL;
  try {
    status = method.fn(request.payload.data(), request.payload.size(), &reply, method.user_data);
  } catch (...) {
    // A C handler cannot throw; a C++ handler that lets an exception escape is a bug,
    // reported to the caller instead of ending the process. A reply it deferred first
    // stays with the application.
    if (reply.state != icp_reply::State::Deferred) {
      reply.state = icp_reply::State::Error;
      reply.error = "handler for '" + method.name + "' threw an exception";
    }
  }
  if (reply.state != icp_reply::State::Deferred) discard_exports(reply, status, reply_wanted);
  if (!reply_wanted) return;
  send_reply(session, id, method.name, reply, status);
}

// A call on a remote object: the object's handler with the method name after "#<id>.".
struct ObjectCall {
  std::shared_ptr<RemoteObject> object;
  std::string method;
};
int run_object(const std::uint8_t* req, std::size_t len, icp_reply* reply, void* user_data) {
  auto* call = static_cast<ObjectCall*>(user_data);
  return call->object->handler(call->object->object, call->method.c_str(), req, len, reply);
}

}  // namespace

icp_reply* defer_reply(icp_reply& reply) {
  if (reply.deferred) throw TransportError(ICP_ERR_STATE, "the reply is already deferred");
  if (reply.state != icp_reply::State::Empty) throw TransportError(ICP_ERR_STATE, "the reply was already set");
  auto later = std::make_unique<icp_reply>();
  later->max_payload = reply.max_payload;
  later->owned_session = *reply.session;
  later->session = &later->owned_session;
  later->request_id = reply.request_id;
  later->reply_wanted = reply.reply_wanted;
  later->owned_method = *reply.method;
  later->method = &later->owned_method;
  later->keep_alive = reply.keep_alive;
  later->scope = reply.scope;
  later->objects = reply.objects;
  later->exported = std::move(reply.exported);
  later->deferred = true;
  reply.state = icp_reply::State::Deferred;
  return later.release();
}

void finish_deferred(icp_reply* reply) noexcept {
  std::unique_ptr<icp_reply> owned(reply);
  struct FinishScope {
    icp_reply& reply;
    ~FinishScope() {
      if (reply.scope) reply.scope->finish();
    }
  } finish{*reply};
  discard_exports(*reply, ICP_OK, reply->reply_wanted);
  if (!reply->reply_wanted) return;
  try {
    send_reply(reply->owned_session, reply->request_id, reply->owned_method, *reply, ICP_OK);
  } catch (const std::exception& ex) {   // e.g. out of memory while encoding
    try {
      send_error(reply->owned_session, reply->request_id, ICP_ERR_INTERNAL, ex.what());
    } catch (...) {
    }
  }
}

struct Server::Core : std::enable_shared_from_this<Server::Core> {
  Core(std::size_t max_count, std::size_t max_bytes, std::shared_ptr<transport::IoRuntime> rt)
      : max_queued(max_count), max_queued_bytes(max_bytes), runtime(std::move(rt)) {}

  std::shared_mutex methods_mutex;
  std::unordered_map<std::string, std::shared_ptr<const Method>> methods;

  // Permissions (Phase 5), under methods_mutex: pattern -> who may call. A pattern ending
  // in '*' is a prefix ("*" alone: every method).
  struct Rule {
    bool any = false;                  // "*": any verified caller
    std::vector<std::string> names;    // lower case
  };
  std::map<std::string, Rule> rules;

  static std::string lower(std::string text) {
    for (char& c : text)
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
  }

  // Empty if 'caller' may call 'method'; else why not. Exact rules first, then the longest
  // matching prefix.
  std::string denied(const std::string& method, const std::string& caller) {
    std::shared_lock lock(methods_mutex);
    if (rules.empty()) return {};
    const Rule* rule = nullptr;
    if (const auto it = rules.find(method); it != rules.end()) {
      rule = &it->second;
    } else {
      std::size_t best = 0;
      for (const auto& [pattern, r] : rules) {
        if (pattern.back() != '*') continue;
        const std::size_t n = pattern.size() - 1;
        if (method.compare(0, n, pattern, 0, n) == 0 && (!rule || n >= best)) {
          rule = &r;
          best = n;
        }
      }
    }
    if (!rule) return {};
    if (caller.empty())
      return "'" + method + "' needs a verified caller (tls:// or pipe://); this connection has none";
    if (rule->any) return {};
    const std::string name = lower(caller);
    for (const auto& n : rule->names)
      if (n == name) return {};
    return "caller '" + caller + "' may not call '" + method + "'";
  }

  // Set by start before the transport runs; not changed while it runs.
  std::unique_ptr<WorkerPool> pool;
  std::shared_ptr<transport::Server> transport;

  // Requests waiting for a worker (admission control).
  const std::size_t max_queued;
  const std::size_t max_queued_bytes;
  std::atomic<std::size_t> queued{0};
  std::atomic<std::size_t> queued_bytes{0};
  std::atomic<std::uint64_t> dropped{0};
  const std::shared_ptr<transport::IoRuntime> runtime;   // kept alive by deferred replies
  std::shared_ptr<ObjectTable> objects;                  // set by the Server constructor

  // Requests that may still be cancelled: per connection, by request id. An entry is
  // removed when its request is answered (CallScope::finish).
  std::mutex running_mutex;
  std::unordered_map<const Session*, std::unordered_map<std::uint64_t, std::weak_ptr<CallScope>>> running;

  void track(const std::shared_ptr<Session>& session, std::uint64_t id, const std::shared_ptr<CallScope>& scope) {
    const Session* key = session.get();
    std::weak_ptr<Core> weak_core = weak_from_this();
    const CallScope* raw = scope.get();
    scope->on_finish = [weak_core, key, id, raw] {
      if (auto core = weak_core.lock()) core->untrack(key, id, raw);
    };
    std::lock_guard lock(running_mutex);
    running[key][id] = scope;
  }
  void untrack(const Session* key, std::uint64_t id, const CallScope* scope) {
    std::lock_guard lock(running_mutex);
    const auto s = running.find(key);
    if (s == running.end()) return;
    const auto r = s->second.find(id);
    // Only our own entry: a later connection may reuse the address and the id.
    if (r == s->second.end()) return;
    if (auto held = r->second.lock(); held && held.get() != scope) return;
    s->second.erase(r);
    if (s->second.empty()) running.erase(s);
  }
  // A Cancel frame from the caller.
  void cancel_request(const Session* key, std::uint64_t id) {
    std::shared_ptr<CallScope> scope;
    {
      std::lock_guard lock(running_mutex);
      if (const auto s = running.find(key); s != running.end())
        if (const auto r = s->second.find(id); r != s->second.end()) scope = r->second.lock();
    }
    if (scope) scope->cancel();
  }
  // The caller's connection closed: nobody waits for its requests any more.
  void session_closed(const Session& session) {
    objects->session_closed(session);
    const Session* key = &session;
    std::unordered_map<std::uint64_t, std::weak_ptr<CallScope>> requests;
    {
      std::lock_guard lock(running_mutex);
      const auto s = running.find(key);
      if (s == running.end()) return;
      requests.swap(s->second);
      running.erase(s);
    }
    for (auto& [id, weak] : requests)
      if (auto scope = weak.lock()) scope->cancel();
  }
  // The server stops: every request still running is cancelled.
  void cancel_all() {
    decltype(running) all;
    {
      std::lock_guard lock(running_mutex);
      all.swap(running);
    }
    for (auto& [key, requests] : all)
      for (auto& [id, weak] : requests)
        if (auto scope = weak.lock()) scope->cancel();
  }

  // Reserves room for one request; false if a limit would be exceeded.
  bool admit(std::size_t bytes) {
    const std::size_t n = queued.fetch_add(1) + 1;
    const std::size_t b = queued_bytes.fetch_add(bytes) + bytes;
    if (n <= max_queued && b <= max_queued_bytes) return true;
    release(bytes);
    return false;
  }
  void release(std::size_t bytes) {
    queued.fetch_sub(1);
    queued_bytes.fetch_sub(bytes);
  }

  // "#sub" / "#unsub" (Phase 4): the payload is the topic. Runs on the I/O strand.
  static void subscription(const std::shared_ptr<Session>& session, const Frame& frame, bool reply_wanted) {
    const std::string topic(frame.payload.begin(), frame.payload.end());
    std::string error;
    int status = ICP_OK;
    if (!session->events) {
      status = ICP_ERR_STATE;
      error = "'" + frame.method + "': this client did not announce events in its handshake";
    } else if (error = check_topic(topic); !error.empty()) {
      status = ICP_ERR_INVALID_ARG;
    } else if (frame.method == kSubscribeMethod) {
      session->subscribe(topic);
    } else {
      session->unsubscribe(topic);
    }
    if (!reply_wanted) return;
    if (status != ICP_OK) return send_error(session, frame.request_id, status, std::move(error));
    Frame done;
    done.type = FrameType::Response;
    done.request_id = frame.request_id;
    session->send(done);
  }

  // Runs on the connection's I/O strand.
  void dispatch(const std::shared_ptr<Session>& session, Frame&& frame) {
    if (frame.type == FrameType::Cancel) return cancel_request(session.get(), frame.request_id);
    const bool reply_wanted =
        frame.type == FrameType::Request && !(frame.flags & protocol::FrameFlags::NoReply);
    if (frame.method == kSubscribeMethod || frame.method == kUnsubscribeMethod)
      return subscription(session, frame, reply_wanted);
    objects->seen(session);
    std::shared_ptr<const Method> method;
    std::shared_ptr<ObjectCall> object_call;   // kept by the job: the object outlives its call
    if (!frame.method.empty() && frame.method[0] == '#') {
      const auto name = parse_object_call(frame.method);
      auto object = name ? objects->find(name->id) : nullptr;
      if (!object) {
        if (reply_wanted)
          send_error(session, frame.request_id, ICP_ERR_NOT_FOUND,
                     name ? object_text(name->id) + " no longer exists"
                          : "'" + frame.method + "' is not a call to an object (#<16 hex digits>.<method>)");
        return;
      }
      if (name->method == "~") {   // release; only the lease holder may
        const bool released = objects->release_by(*session, name->id);
        if (!reply_wanted) return;
        if (!released)
          return send_error(session, frame.request_id, ICP_ERR_STATE,
                            object_text(name->id) + " is leased to another client: only it can release the object");
        Frame done;
        done.type = FrameType::Response;
        done.request_id = frame.request_id;
        return session->send(done);
      }
      object_call = std::make_shared<ObjectCall>(ObjectCall{std::move(object), name->method});
      auto m = std::make_shared<Method>();
      m->name = name->method;
      m->fn = run_object;
      m->user_data = object_call.get();
      method = std::move(m);
    } else {
      std::shared_lock lock(methods_mutex);
      if (const auto it = methods.find(frame.method); it != methods.end()) method = it->second;
    }
    if (!method) {
      if (reply_wanted) send_error(session, frame.request_id, ICP_ERR_NOT_FOUND, "unknown method '" + frame.method + "'");
      return;
    }
    if (!object_call) {
      if (auto why = denied(frame.method, session->identity); !why.empty()) {
        transport::audit(ICP_LOG_WARN, "denied", session->peer(), session->identity, frame.method, why);
        if (reply_wanted) send_error(session, frame.request_id, ICP_ERR_AUTH, std::move(why));
        return;
      }
    }
    const std::uint64_t id = frame.request_id;
    const std::size_t bytes = frame.payload.size();
    if (!admit(bytes)) {
      if (reply_wanted)
        send_error(session, id, ICP_ERR_BUSY,
                   "server is busy: " + std::to_string(queued.load()) + " requests are waiting for a worker; retry later");
      else
        ++dropped;
      return;
    }
    auto scope = scope_for_request(frame.context, method->name, session->identity);
    if (reply_wanted) track(session, id, scope);
    auto request = std::make_shared<const Frame>(std::move(frame));
    // 'this' is safe in the job: jobs run only while the pool exists, and the pool is
    // owned by this Core.
    const bool posted = pool->post([this, session, method, object_call, request, scope, reply_wanted, bytes] {
      release(bytes);   // no longer waiting
      try {
        if (object_call && object_call->object->gone) {   // released while it waited
          if (reply_wanted)
            send_error(session, request->request_id, ICP_ERR_NOT_FOUND,
                       object_text(object_call->object->id) + " no longer exists");
          scope->finish();
          return;
        }
        run_handler(session, *method, *request, scope, reply_wanted, runtime, objects);
      } catch (const std::exception& ex) {   // e.g. out of memory while encoding the reply
        if (reply_wanted) send_error(session, request->request_id, ICP_ERR_INTERNAL, ex.what());
      }
    });
    if (!posted) {
      release(bytes);
      if (reply_wanted) send_error(session, id, ICP_ERR_STATE, "server is stopping");
    }
  }
};

Server::Server(transport::Endpoint endpoint, ServerOptions options,
               std::shared_ptr<transport::IoRuntime> runtime)
    : endpoint_(std::move(endpoint)),
      options_(std::move(options)),
      runtime_(runtime ? std::move(runtime) : transport::IoRuntime::shared()),
      core_(std::make_shared<Core>(options_.max_queued, options_.max_queued_bytes, runtime_)) {
  // Free callbacks run on a worker; when the pool has stopped (or the server is gone),
  // the job is dropped and its destructor frees the object on the dropping thread.
  std::weak_ptr<Core> weak = core_;
  core_->objects = std::make_shared<ObjectTable>(runtime_, [weak](std::function<void()> job) {
    auto core = weak.lock();
    if (core && core->pool && core->pool->post(job)) return;
    job();
  });
}

Server::~Server() { stop(); }

void Server::add(Method method) {
  if (!method.fn) throw TransportError(ICP_ERR_INVALID_ARG, "handler is NULL");
  if (method.name.empty()) throw TransportError(ICP_ERR_INVALID_ARG, "method name is empty");
  if (method.name[0] == '#')
    throw TransportError(ICP_ERR_INVALID_ARG, "method names starting with '#' are calls to remote objects");
  if (method.name.size() > protocol::kMaxMethodLength)
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "method name is longer than " + std::to_string(protocol::kMaxMethodLength) + " bytes");

  std::lock_guard lock(mutex_);
  if (state_ == State::Stopped) throw TransportError(ICP_ERR_STATE, "server is stopped");
  if (state_ == State::Running && !options_.allow_late_registration)
    throw TransportError(ICP_ERR_STATE, "register methods before starting the server ('" + method.name + "')");

  std::unique_lock methods_lock(core_->methods_mutex);
  auto [it, inserted] = core_->methods.try_emplace(method.name, nullptr);
  if (!inserted) throw TransportError(ICP_ERR_INVALID_ARG, "method '" + method.name + "' is already registered");
  try {
    it->second = std::make_shared<const Method>(std::move(method));
  } catch (...) {
    core_->methods.erase(it);
    throw;
  }
}

void Server::start(int worker_threads) {
  if (worker_threads == 0) worker_threads = kDefaultWorkers;
  if (worker_threads < 0 || worker_threads > kMaxWorkers)
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "worker_threads must be 0 (default) to " + std::to_string(kMaxWorkers));

  std::lock_guard lock(mutex_);
  if (state_ != State::Created)
    throw TransportError(ICP_ERR_STATE, state_ == State::Running ? "server is already started" : "server is stopped");

  core_->pool = std::make_unique<WorkerPool>(worker_threads, "icp-worker");
  transport::ServerOptions transport_options;
  transport_options.auth_token = options_.auth_token;
  transport_options.pipe_access = pipe_access_;
  transport_options.tls = tls_;
  core_->transport = transport::Server::create(endpoint_, std::move(transport_options), runtime_);
  try {
    std::weak_ptr<Core> weak = core_;
    core_->transport->start(
        [weak](const std::shared_ptr<Session>& session, Frame&& frame) {
          if (auto core = weak.lock()) core->dispatch(session, std::move(frame));
        },
        [weak](const std::shared_ptr<Session>& session) {
          if (auto core = weak.lock()) core->session_closed(*session);
        });
  } catch (...) {
    core_->transport.reset();
    core_->pool.reset();   // joins the idle workers
    throw;
  }
  endpoint_text_ = core_->transport->local_endpoint().to_string();
  state_ = State::Running;
}

void Server::stop() {
  {
    std::lock_guard lock(mutex_);
    if (state_ == State::Stopped) return;
    if (core_->pool && core_->pool->in_worker_thread())
      throw TransportError(ICP_ERR_STATE, "a server cannot be stopped from one of its own handlers");
    const bool was_running = state_ == State::Running;
    state_ = State::Stopped;
    if (!was_running) return;
  }
  // Outside the lock: running handlers may still call add() (default server).
  core_->cancel_all();        // running handlers hear that they should stop
  core_->transport->stop();   // no new requests; connections close
  core_->pool->stop();        // queued requests dropped, running handlers finish
  core_->objects->close();    // every object freed, on this thread
}

bool Server::revoke(std::uint64_t id) { return core_->objects->remove(id); }
void Server::set_object_grace(std::chrono::milliseconds grace) { core_->objects->set_grace(grace); }

void Server::set_pipe_access(const std::string& accounts) {
  if (endpoint_.kind != transport::Endpoint::Kind::Pipe)
    throw TransportError(ICP_ERR_INVALID_ARG, "pipe access applies to pipe:// servers only");
#ifdef _WIN32
  std::string resolved = transport::resolve_pipe_access(accounts);
  std::lock_guard lock(mutex_);
  if (state_ != State::Created) throw TransportError(ICP_ERR_STATE, "set the pipe access before starting the server");
  pipe_access_ = std::move(resolved);
#else
  (void)accounts;
  throw TransportError(ICP_ERR_INVALID_ARG, "pipes are available on Windows only");
#endif
}
std::size_t Server::object_count() const { return core_->objects->count(); }

void Server::set_tls(const transport::TlsConfig& config) {
  if (!endpoint_.tls) throw TransportError(ICP_ERR_INVALID_ARG, "TLS applies to tls:// servers only");
  auto tls = transport::TlsContext::create(config, transport::TlsContext::Role::Server);
  std::lock_guard lock(mutex_);
  if (state_ != State::Created) throw TransportError(ICP_ERR_STATE, "set TLS before starting the server");
  tls_ = std::move(tls);
}

void Server::allow(const std::string& pattern, const std::optional<std::string>& names) {
  check_pattern(pattern);
  std::optional<Core::Rule> rule;
  if (names) {
    rule.emplace();
    std::size_t start = 0;
    while (start <= names->size()) {
      const std::size_t end = std::min(names->find(',', start), names->size());
      std::string name = names->substr(start, end - start);
      const auto first = name.find_first_not_of(" \t");
      name = first == std::string::npos ? std::string() : name.substr(first, name.find_last_not_of(" \t") - first + 1);
      if (name == "*")
        rule->any = true;
      else if (!name.empty())
        rule->names.push_back(Core::lower(std::move(name)));
      start = end + 1;
    }
  }
  std::unique_lock lock(core_->methods_mutex);
  if (rule)
    core_->rules[pattern] = std::move(*rule);
  else
    core_->rules.erase(pattern);
}

void Server::check_pattern(const std::string& pattern) {
  if (pattern.empty()) throw TransportError(ICP_ERR_INVALID_ARG, "method pattern is empty");
  if (pattern.size() > protocol::kMaxMethodLength + 1)
    throw TransportError(ICP_ERR_INVALID_ARG, "method pattern is longer than " +
                                                  std::to_string(protocol::kMaxMethodLength) + " bytes");
  if (pattern.find('*') < pattern.size() - 1)
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "'*' may only end a method pattern ('Motion.*'), not appear inside: '" + pattern + "'");
  if (pattern[0] == '#')
    throw TransportError(ICP_ERR_INVALID_ARG, "remote objects and events have no permissions in 1.1: '" + pattern + "'");
}

std::uint64_t export_object(icp_reply& reply, void* object, icp_object_handler handler, icp_object_free on_free) {
  if (!reply.objects || !reply.session || !*reply.session)
    throw TransportError(ICP_ERR_STATE, "this reply cannot carry objects");
  if (!reply.deferred && reply.state == icp_reply::State::Deferred)
    throw TransportError(ICP_ERR_STATE, "the reply was deferred: export through the deferred reply");
  reply.exported.reserve(reply.exported.size() + 1);   // no throw after the export
  const std::uint64_t id = reply.objects->add(*reply.session, object, handler, on_free);
  reply.exported.push_back(id);
  return id;
}

bool Server::in_handler_thread() const {
  std::lock_guard lock(mutex_);
  return core_->pool && core_->pool->in_worker_thread();
}

std::uint64_t Server::dropped_notifications() const { return core_->dropped.load(); }

std::string check_topic(std::string_view topic) {
  if (topic.empty()) return "a topic must not be empty";
  if (topic.size() > 255) return "topic is longer than 255 bytes";
  if (topic.find('\0') != std::string_view::npos) return "topic contains a NUL character";
  return {};
}

std::size_t Server::publish(const std::string& topic, std::span<const std::uint8_t> data) {
  if (auto error = check_topic(topic); !error.empty()) throw TransportError(ICP_ERR_INVALID_ARG, error);
  std::shared_ptr<transport::Server> transport;
  {
    std::lock_guard lock(mutex_);
    if (state_ != State::Running) throw TransportError(ICP_ERR_STATE, "the server is not running");
    transport = core_->transport;
  }
  Frame event;
  event.type = FrameType::Event;
  event.method = topic;
  event.payload.assign(data.begin(), data.end());
  const auto bytes = std::make_shared<const std::vector<std::uint8_t>>(protocol::encode(event));
  const Session::EventLimits limits{options_.max_queued_events, options_.max_queued_event_bytes};
  std::size_t queued = 0;
  for (const auto& session : transport->sessions()) {
    if (!session->authenticated || !session->events || !session->subscribed(topic)) continue;
    session->send_event(topic, bytes, limits);
    ++queued;
  }
  return queued;
}

std::uint64_t Server::dropped_events() const {
  std::shared_ptr<transport::Server> transport;
  {
    std::lock_guard lock(mutex_);
    transport = core_->transport;
  }
  std::uint64_t n = 0;
  if (transport)
    for (const auto& session : transport->sessions()) n += session->dropped_events();
  return n;
}

bool Server::is_running() const {
  std::lock_guard lock(mutex_);
  return state_ == State::Running;
}

}  // namespace icp::rpc
