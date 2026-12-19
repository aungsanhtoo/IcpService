// c_api.cpp - exported C functions of icpservice.dll.
// Every export catches all exceptions and reports them through icp_last_error().
//
// Implemented: basics, server, reply, client and typed methods (Phase 1, task 4), and
// the one-line calls with the connection pool and the default server (task 5), and
// asynchronous calls (Phase 3, task 1), deferred replies (task 2) and heartbeats (task 3).
// icp_configure comes later in Phase 5 (task 4).

#include "icpservice.h"

#include "protocol/frame.hpp"
#include "rpc/call_context.hpp"
#include "rpc/objects.hpp"
#include "rpc/connection_pool.hpp"
#include "rpc/server.hpp"
#include "rpc/signature.hpp"
#include "rpc/subscriptions.hpp"
#include "rpc/worker_pool.hpp"
#include "transport/client.hpp"
#include "transport/endpoint.hpp"
#include "transport/errors.hpp"
#include "transport/log.hpp"
#include "transport/tls.hpp"

#include <algorithm>
#include <climits>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#ifndef ICP_VERSION_STRING
#error "ICP_VERSION_STRING must be defined by the build"
#endif

struct icp_server {
  icp_server(icp::transport::Endpoint endpoint, icp::rpc::ServerOptions options)
      : impl(std::move(endpoint), std::move(options)) {}
  icp::rpc::Server impl;
};

// A client handle keeps its one connection in a private pool, so a connection that was
// closed (by the server, the network or a missing heartbeat) is opened again by the next
// call, as for icp_call. The state is shared with asynchronous calls that are still
// connecting, so destroying the handle never waits for them.
// The call chain a thread is in (icp_context_get); shares the scope of the request.
struct icp_context {
  std::shared_ptr<icp::rpc::CallScope> scope;
};

namespace {

// 'context', or this thread's chain when it is NULL; nullptr when there is none.
std::shared_ptr<icp::rpc::CallScope> scope_of(const icp_context* context) {
  return context ? context->scope : icp::rpc::current_scope();
}

}  // namespace

struct icp_client {
  struct State {
    State(icp::transport::Endpoint e, icp::transport::ClientOptions options)
        : endpoint(std::move(e)), pool(std::move(options)) {}
    icp::transport::Endpoint endpoint;
    icp::rpc::ConnectionPool pool;
    std::atomic<bool> destroyed{false};
    // Events (Phase 4): made by the first icp_client_subscribe.
    std::mutex subscriptions_mutex;
    std::shared_ptr<icp::rpc::Subscriptions> subscriptions;
  };
  std::shared_ptr<State> state;
  std::chrono::milliseconds connect_timeout{0};   // for reconnecting in icp_client_notify
};

namespace {

thread_local std::string g_last_error;

int fail(int status, std::string message) noexcept {
  try {
    g_last_error = std::move(message);
  } catch (...) {
    // Out of memory while storing the message: keep the status.
  }
  return status;
}

// Runs fn, clearing the last error first and turning any exception into a status.
template <typename Fn>
int guarded(Fn&& fn) noexcept {
  try {
    g_last_error.clear();
    return fn();
  } catch (const icp::transport::TransportError& ex) {
    return fail(ex.status(), ex.what());
  } catch (const std::invalid_argument& ex) {
    return fail(ICP_ERR_INVALID_ARG, ex.what());
  } catch (const std::bad_alloc&) {
    return fail(ICP_ERR_INTERNAL, "out of memory");
  } catch (const std::exception& ex) {
    return fail(ICP_ERR_INTERNAL, ex.what());
  } catch (...) {
    return fail(ICP_ERR_INTERNAL, "unknown exception");
  }
}

// Parses an endpoint string; throws TransportError(ICP_ERR_INVALID_ARG) if invalid.
std::optional<icp::transport::Endpoint> parse(const char* text) {
  if (!text) throw icp::transport::TransportError(ICP_ERR_INVALID_ARG, "endpoint is NULL");
  std::string error;
  auto ep = icp::transport::parse_endpoint(text, &error);
  if (!ep) throw icp::transport::TransportError(ICP_ERR_INVALID_ARG, error);
  return ep;
}

// Named pipes are Windows only until the Unix domain socket transport (Phase 6). A server
// refuses them when it is created, so the error comes where the endpoint is given.
void require_supported(const icp::transport::Endpoint& ep) {
#ifndef _WIN32
  if (ep.kind == icp::transport::Endpoint::Kind::Pipe)
    throw icp::transport::TransportError(ICP_ERR_INVALID_ARG,
                                         "named pipes are only available on Windows: " + ep.to_string());
#else
  (void)ep;
#endif
}

int check_request(const char* function, const char* method, const uint8_t* req, size_t req_len) {
  if (!method || !*method) return fail(ICP_ERR_INVALID_ARG, std::string(function) + ": method is NULL or empty");
  if (!req && req_len > 0) return fail(ICP_ERR_INVALID_ARG, std::string(function) + ": req is NULL");
  return ICP_OK;
}

// Process-wide state of the one-line calls (level 3). Allocated on first use and never
// destroyed: a destructor would run while the DLL unloads, when stopping and joining
// threads deadlocks on Windows. icp_shutdown is the controlled stop.
struct Globals {
  std::mutex mutex;
  bool shut_down = false;
  std::unique_ptr<icp::rpc::ConnectionPool> pool;   // created by the first icp_call
  std::vector<icp::rpc::Method> pending;            // icp_serve before icp_listen
  std::unique_ptr<icp::rpc::Server> server;         // the default server, from icp_listen
  std::unique_ptr<icp::rpc::WorkerPool> callbacks;  // runs async results, from the first async call
  std::optional<icp::transport::TlsConfig> tls;     // icp_set_tls: for icp_listen on tls://
  std::shared_ptr<icp::transport::TlsContext> client_tls;   // icp_set_tls: for the pool
  // icp_allow before icp_listen, in order (applied at listen; also kept for a retry).
  std::vector<std::pair<std::string, std::optional<std::string>>> rules;
};

// Copies an icp_tls_config. Throws TransportError(ICP_ERR_INVALID_ARG) for a NULL or too
// small struct (struct_size must cover every field of version 1.1).
icp::transport::TlsConfig tls_config(const char* function, const icp_tls_config* config) {
  using icp::transport::TransportError;
  if (!config) throw TransportError(ICP_ERR_INVALID_ARG, std::string(function) + ": config is NULL");
  if (config->struct_size < sizeof(icp_tls_config))
    throw TransportError(ICP_ERR_INVALID_ARG, std::string(function) + ": config->struct_size is " +
                                                  std::to_string(config->struct_size) + ", expected " +
                                                  std::to_string(sizeof(icp_tls_config)));
  auto text = [](const char* p) { return p ? std::string(p) : std::string(); };
  icp::transport::TlsConfig c;
  c.ca_file = text(config->ca_file);
  c.cert_file = text(config->cert_file);
  c.key_file = text(config->key_file);
  c.key_password = text(config->key_password);
  c.crl_file = text(config->crl_file);
  c.peers = icp::transport::split_names(text(config->peers));
  return c;
}

Globals& globals() {
  static Globals* g = new Globals();
  return *g;
}

constexpr int kCallbackThreads = 4;

// The threads that run the results of asynchronous calls, created on first use; NULL
// after icp_shutdown. Never destroyed (see Globals), so the pointer stays valid.
icp::rpc::WorkerPool* callback_pool() {
  auto& g = globals();
  std::lock_guard lock(g.mutex);
  if (g.shut_down) return nullptr;
  if (!g.callbacks) g.callbacks = std::make_unique<icp::rpc::WorkerPool>(kCallbackThreads, "icp-callback");
  return g.callbacks.get();
}

// Completion of an asynchronous call: runs on_result on a callback thread, with the
// error text in icp_last_error(). Once the pool has stopped (icp_shutdown), on the
// thread that completes the call. The callback runs in the call chain of the code that
// started the call, so the calls it makes continue that chain.
icp::transport::Client::Completion deliver_to(icp::rpc::WorkerPool* pool, icp_result_cb on_result,
                                              void* user_data, std::shared_ptr<const icp::rpc::OutgoingCall> call) {
  return [pool, on_result, user_data, call](icp::transport::CallResult&& result) {
    auto job = [on_result, user_data, call, r = std::make_shared<icp::transport::CallResult>(std::move(result))] {
      icp::rpc::ScopeGuard scope(call->parent);
      try {
        icp::rpc::record_result(*call, r->status, r->error, r->message, r->chain);
        g_last_error = r->status == ICP_OK ? std::string() : r->error;
      } catch (...) {
      }
      const bool data = r->status == ICP_OK && !r->payload.empty();
      on_result(r->status, data ? r->payload.data() : nullptr, data ? r->payload.size() : 0, user_data);
    };
    if (!pool->post(job)) job();
  };
}

// 'peer' is an endpoint ("tcp://pc-b:5555") or a peer name. Names need a configuration
// file (icp_configure, Phase 5); until then every name is unknown.
icp::transport::Endpoint resolve_peer(const char* peer) {
  if (!peer || !*peer) throw icp::transport::TransportError(ICP_ERR_INVALID_ARG, "peer is NULL or empty");
  if (!std::strstr(peer, "://"))
    throw icp::transport::TransportError(
        ICP_ERR_NOT_FOUND, std::string("unknown peer '") + peer +
                               "': peer names need icp_configure (Phase 5); use an endpoint such as tcp://host:port");
  return *parse(peer);
}

// Asynchronous call through a pool: at once on an open connection, otherwise connects on
// a callback thread and then calls with the time left. 'owner' keeps the pool alive
// until the job has run; 'destroyed' (optional) stops a job whose client handle is gone.
int pool_call_async(const char* function, icp::rpc::ConnectionPool& pool, std::shared_ptr<void> owner,
                    const std::atomic<bool>* destroyed, const icp::transport::Endpoint& endpoint,
                    const char* method, const uint8_t* req, size_t req_len, int timeout_ms,
                    icp_result_cb on_result, void* user_data, icp::rpc::WorkerPool* callbacks) {
  using icp::transport::CallResult;
  auto call = std::make_shared<const icp::rpc::OutgoingCall>(
      icp::rpc::prepare_call(method, std::chrono::milliseconds(timeout_ms)));
  const auto timeout = call->timeout;
  auto done = deliver_to(callbacks, on_result, user_data, call);
  if (auto client = pool.try_get(endpoint)) {
    client->call_async(method, {req, req_len}, timeout, std::move(done), call->context, call->parent);
    return ICP_OK;
  }
  auto job = [&pool, owner, destroyed, endpoint, timeout, done, call, name = std::string(method),
              request = std::vector<uint8_t>(req, req + req_len)]() mutable {
    if (destroyed && *destroyed) return done(CallResult{ICP_ERR_DISCONNECTED, {}, "the client was destroyed", {}, {}});
    const auto start = std::chrono::steady_clock::now();
    std::shared_ptr<icp::transport::Client> client;
    try {
      client = pool.get(endpoint, timeout);
    } catch (const icp::transport::TransportError& ex) {
      return done(CallResult{ex.status(), {}, ex.what(), {}, {}});
    } catch (const std::exception& ex) {
      return done(CallResult{ICP_ERR_INTERNAL, {}, ex.what(), {}, {}});
    }
    auto left = timeout;
    auto context = call->context;
    if (timeout.count() >= 0) {
      left = std::max(timeout - std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - start),
                      std::chrono::milliseconds(0));
      context.dl_ms = left.count();
    }
    client->call_async(name, request, left, std::move(done), context, call->parent);
  };
  if (!callbacks->post(std::move(job))) return fail(ICP_ERR_STATE, std::string(function) + ": icp_shutdown was called");
  return ICP_OK;
}

// Registers a method on the default server, or keeps it until icp_listen.
int serve(icp::rpc::Method method) {
  using icp::transport::TransportError;
  if (!method.fn) throw TransportError(ICP_ERR_INVALID_ARG, "handler is NULL");
  if (method.name.empty()) throw TransportError(ICP_ERR_INVALID_ARG, "method name is empty");
  if (method.name.size() > icp::protocol::kMaxMethodLength)
    throw TransportError(ICP_ERR_INVALID_ARG, "method name is too long");

  auto& g = globals();
  std::lock_guard lock(g.mutex);
  if (g.shut_down) throw TransportError(ICP_ERR_STATE, "icp_shutdown was called");
  if (g.server) {
    g.server->add(std::move(method));   // served at once
    return ICP_OK;
  }
  for (const auto& m : g.pending)
    if (m.name == method.name)
      throw TransportError(ICP_ERR_INVALID_ARG, "method '" + method.name + "' is already registered");
  g.pending.push_back(std::move(method));
  return ICP_OK;
}

}  // namespace

extern "C" {

// ---- basics -----------------------------------------------------------------

ICP_API const char* icp_version(void) { return ICP_VERSION_STRING; }

ICP_API const char* icp_last_error(void) { return g_last_error.c_str(); }

ICP_API void icp_set_logger(icp_log_cb cb, int min_level, void* user_data) {
  icp::transport::set_logger(cb, min_level, user_data);
}

ICP_API void icp_buffer_free(uint8_t* buf) { std::free(buf); }

// ---- server -----------------------------------------------------------------

ICP_API int icp_server_create(const char* endpoint, const char* auth_token, icp_server** out) {
  return guarded([&] {
    if (!out) return fail(ICP_ERR_INVALID_ARG, "icp_server_create: out is NULL");
    *out = nullptr;
    const auto ep = parse(endpoint);
    require_supported(*ep);
    auto server = std::make_unique<icp_server>(*ep, icp::rpc::ServerOptions{auth_token ? auth_token : ""});
    *out = server.release();
    return int{ICP_OK};
  });
}

ICP_API int icp_server_register(icp_server* server, const char* method, icp_handler fn, void* user_data) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_register: server is NULL");
    if (!method) return fail(ICP_ERR_INVALID_ARG, "icp_server_register: method is NULL");
    server->impl.add(icp::rpc::Method{method, fn, user_data, std::nullopt});
    return int{ICP_OK};
  });
}

ICP_API int icp_server_start(icp_server* server, int worker_threads) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_start: server is NULL");
    server->impl.start(worker_threads);
    return int{ICP_OK};
  });
}

ICP_API const char* icp_server_endpoint(icp_server* server) {
  if (!server || server->impl.endpoint().empty()) return nullptr;
  return server->impl.endpoint().c_str();
}

ICP_API int icp_server_stop(icp_server* server) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_stop: server is NULL");
    server->impl.stop();
    return int{ICP_OK};
  });
}

ICP_API void icp_server_destroy(icp_server* server) {
  if (!server) return;
  try {
    if (server->impl.in_handler_thread()) {
      // Called from one of the server's own handlers, whose worker cannot be joined
      // from itself: a helper thread deletes the server once the handler returns.
      std::thread([server] { delete server; }).detach();
      return;
    }
    delete server;
  } catch (...) {
    // No helper thread could be started: leaking the server is better than a deadlock.
  }
}

ICP_API int icp_reply_set(icp_reply* reply, const uint8_t* data, size_t len) {
  return guarded([&] {
    if (!reply) return fail(ICP_ERR_INVALID_ARG, "icp_reply_set: reply is NULL");
    if (!data && len > 0) return fail(ICP_ERR_INVALID_ARG, "icp_reply_set: data is NULL");
    if (reply->state != icp_reply::State::Empty)
      return fail(ICP_ERR_STATE, reply->state == icp_reply::State::Deferred
                                     ? "icp_reply_set: the reply was deferred; finish the deferred handle"
                                     : "icp_reply_set: the reply was already set");
    if (len > reply->max_payload)
      return fail(ICP_ERR_INVALID_ARG, "icp_reply_set: reply of " + std::to_string(len) +
                                           " bytes exceeds the maximum of " + std::to_string(reply->max_payload));
    reply->payload.assign(data, data + len);
    reply->state = icp_reply::State::Result;
    if (reply->deferred) icp::rpc::finish_deferred(reply);   // sent; the handle is gone
    return int{ICP_OK};
  });
}

ICP_API int icp_reply_error(icp_reply* reply, const char* message) {
  return guarded([&] {
    if (!reply) return fail(ICP_ERR_INVALID_ARG, "icp_reply_error: reply is NULL");
    if (reply->state != icp_reply::State::Empty)
      return fail(ICP_ERR_STATE, reply->state == icp_reply::State::Deferred
                                     ? "icp_reply_error: the reply was deferred; finish the deferred handle"
                                     : "icp_reply_error: the reply was already set");
    reply->error = message ? message : "";
    reply->state = icp_reply::State::Error;
    if (reply->deferred) icp::rpc::finish_deferred(reply);
    return int{ICP_OK};
  });
}

ICP_API int icp_reply_defer(icp_reply* reply, icp_reply** deferred) {
  return guarded([&] {
    if (deferred) *deferred = nullptr;
    if (!reply) return fail(ICP_ERR_INVALID_ARG, "icp_reply_defer: reply is NULL");
    if (!deferred) return fail(ICP_ERR_INVALID_ARG, "icp_reply_defer: deferred is NULL");
    *deferred = icp::rpc::defer_reply(*reply);
    return int{ICP_OK};
  });
}

// ---- client -----------------------------------------------------------------

ICP_API int icp_client_connect(const char* endpoint, const char* auth_token, int timeout_ms,
                               icp_client** out) {
  return guarded([&] {
    if (!out) return fail(ICP_ERR_INVALID_ARG, "icp_client_connect: out is NULL");
    *out = nullptr;
    const auto ep = parse(endpoint);
    icp::transport::ClientOptions options;
    options.auth_token = auth_token ? auth_token : "";
    auto client = std::make_unique<icp_client>();
    client->state = std::make_shared<icp_client::State>(*ep, std::move(options));
    client->connect_timeout = std::chrono::milliseconds(timeout_ms);
    client->state->pool.get(client->state->endpoint, client->connect_timeout);   // fails like a connect
    *out = client.release();
    return int{ICP_OK};
  });
}

ICP_API int icp_client_call(icp_client* client, const char* method, const uint8_t* req, size_t req_len,
                            uint8_t** resp, size_t* resp_len, int timeout_ms) {
  return guarded([&] {
    if (resp) *resp = nullptr;
    if (resp_len) *resp_len = 0;
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_call: client is NULL");
    if (!resp || !resp_len) return fail(ICP_ERR_INVALID_ARG, "icp_client_call: resp and resp_len are required");
    if (const int rc = check_request("icp_client_call", method, req, req_len); rc != ICP_OK) return rc;

    auto& state = *client->state;
    const auto call = icp::rpc::prepare_call(method, std::chrono::milliseconds(timeout_ms));
    auto result = state.pool.call(state.endpoint, method, {req, req_len}, call.timeout, call.context, call.parent);
    icp::rpc::record_result(call, result.status, result.error, result.message, result.chain);
    if (result.status != ICP_OK) return fail(result.status, std::move(result.error));
    if (!result.payload.empty()) {
      auto* buf = static_cast<uint8_t*>(std::malloc(result.payload.size()));
      if (!buf) return fail(ICP_ERR_INTERNAL, "icp_client_call: out of memory");
      std::memcpy(buf, result.payload.data(), result.payload.size());
      *resp = buf;
      *resp_len = result.payload.size();
    }
    return int{ICP_OK};
  });
}

ICP_API int icp_client_call_async(icp_client* client, const char* method, const uint8_t* req, size_t req_len,
                                  int timeout_ms, icp_result_cb on_result, void* user_data) {
  return guarded([&] {
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_call_async: client is NULL");
    if (!on_result) return fail(ICP_ERR_INVALID_ARG, "icp_client_call_async: on_result is NULL");
    if (const int rc = check_request("icp_client_call_async", method, req, req_len); rc != ICP_OK) return rc;
    auto* callbacks = callback_pool();
    if (!callbacks) return fail(ICP_ERR_STATE, "icp_client_call_async: icp_shutdown was called");
    const auto& state = client->state;
    return pool_call_async("icp_client_call_async", state->pool, state, &state->destroyed, state->endpoint, method,
                           req, req_len, timeout_ms, on_result, user_data, callbacks);
  });
}

ICP_API int icp_client_notify(icp_client* client, const char* method, const uint8_t* req, size_t req_len) {
  return guarded([&] {
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_notify: client is NULL");
    if (const int rc = check_request("icp_client_notify", method, req, req_len); rc != ICP_OK) return rc;
    std::string error;
    auto& state = *client->state;
    const auto call = icp::rpc::prepare_call(method, std::chrono::milliseconds(-1));
    const int rc =
        state.pool.get(state.endpoint, client->connect_timeout)->notify(method, {req, req_len}, &error, call.context);
    return rc == ICP_OK ? rc : fail(rc, std::move(error));
  });
}

ICP_API void icp_client_destroy(icp_client* client) {
  if (!client) return;
  try {
    client->state->destroyed = true;
    std::shared_ptr<icp::rpc::Subscriptions> subscriptions;
    {
      std::lock_guard lock(client->state->subscriptions_mutex);
      subscriptions = client->state->subscriptions;
    }
    if (subscriptions) subscriptions->stop();   // no callback runs after this
    client->state->pool.close_all();
  } catch (...) {
  }
  delete client;
}

ICP_API int icp_set_heartbeat(int interval_ms, int timeout_ms) {
  return guarded([&] {
    if (interval_ms < 0 || timeout_ms < 0)
      return fail(ICP_ERR_INVALID_ARG, "icp_set_heartbeat: interval_ms and timeout_ms must not be negative");
    if ((interval_ms == 0) != (timeout_ms == 0))
      return fail(ICP_ERR_INVALID_ARG, "icp_set_heartbeat: use 0 for both interval_ms and timeout_ms to turn heartbeats off");
    if (interval_ms >= timeout_ms && timeout_ms > 0)
      return fail(ICP_ERR_INVALID_ARG, "icp_set_heartbeat: interval_ms must be less than timeout_ms");
    icp::transport::set_default_heartbeat({std::chrono::milliseconds(interval_ms), std::chrono::milliseconds(timeout_ms)});
    return int{ICP_OK};
  });
}

// ---- one-line calls -----------------------------------------------------------

ICP_API int icp_call(const char* peer, const char* method, const uint8_t* req, size_t req_len, int timeout_ms,
                     icp_result_cb on_result, void* user_data) {
  std::vector<uint8_t> payload;
  const int status = guarded([&] {
    if (const int rc = check_request("icp_call", method, req, req_len); rc != ICP_OK) return rc;
    const auto endpoint = resolve_peer(peer);
    icp::rpc::ConnectionPool* pool = nullptr;
    {
      auto& g = globals();
      std::lock_guard lock(g.mutex);
      if (g.shut_down) return fail(ICP_ERR_STATE, "icp_call: icp_shutdown was called");
      if (!g.pool) {
        g.pool = std::make_unique<icp::rpc::ConnectionPool>();
        g.pool->set_tls(g.client_tls);
      }
      pool = g.pool.get();   // never destroyed: safe to use outside the lock
    }
    const auto call = icp::rpc::prepare_call(method, std::chrono::milliseconds(timeout_ms));
    auto result = pool->call(endpoint, method, {req, req_len}, call.timeout, call.context, call.parent);
    icp::rpc::record_result(call, result.status, result.error, result.message, result.chain);
    if (result.status != ICP_OK) return fail(result.status, std::move(result.error));
    payload = std::move(result.payload);
    return int{ICP_OK};
  });
  // On the calling thread, outside every lock; icp_last_error() holds the error text.
  if (on_result) {
    const bool ok = status == ICP_OK && !payload.empty();
    on_result(status, ok ? payload.data() : nullptr, ok ? payload.size() : 0, user_data);
  }
  return status;
}

ICP_API int icp_call_async(const char* peer, const char* method, const uint8_t* req, size_t req_len,
                           int timeout_ms, icp_result_cb on_result, void* user_data) {
  return guarded([&] {
    if (!on_result) return fail(ICP_ERR_INVALID_ARG, "icp_call_async: on_result is NULL");
    if (const int rc = check_request("icp_call_async", method, req, req_len); rc != ICP_OK) return rc;
    const auto endpoint = resolve_peer(peer);
    auto* callbacks = callback_pool();
    icp::rpc::ConnectionPool* pool = nullptr;
    {
      auto& g = globals();
      std::lock_guard lock(g.mutex);
      if (g.shut_down || !callbacks) return fail(ICP_ERR_STATE, "icp_call_async: icp_shutdown was called");
      if (!g.pool) {
        g.pool = std::make_unique<icp::rpc::ConnectionPool>();
        g.pool->set_tls(g.client_tls);
      }
      pool = g.pool.get();   // never destroyed
    }
    return pool_call_async("icp_call_async", *pool, nullptr, nullptr, endpoint, method, req, req_len, timeout_ms,
                           on_result, user_data, callbacks);
  });
}

ICP_API int icp_serve(const char* method, icp_handler fn, void* user_data) {
  return guarded([&] {
    if (!method) return fail(ICP_ERR_INVALID_ARG, "icp_serve: method is NULL");
    return serve(icp::rpc::Method{method, fn, user_data, std::nullopt});
  });
}

ICP_API int icp_listen(const char* endpoint, int worker_threads) {
  return guarded([&] {
    const auto ep = parse(endpoint);
    auto& g = globals();
    std::lock_guard lock(g.mutex);
    if (g.shut_down) return fail(ICP_ERR_STATE, "icp_listen: icp_shutdown was called");
    if (g.server) return fail(ICP_ERR_STATE, "icp_listen: already listening on " + g.server->endpoint());

    // Methods may be added while the default server runs (icp_serve after icp_listen).
    auto server = std::make_unique<icp::rpc::Server>(*ep, icp::rpc::ServerOptions{"", true});
    if (ep->tls) {
      if (!g.tls) return fail(ICP_ERR_INVALID_ARG, "icp_listen: a tls:// endpoint needs icp_set_tls first");
      server->set_tls(*g.tls);
    }
    for (const auto& m : g.pending) server->add(m);
    for (const auto& [method, names] : g.rules) server->allow(method, names);
    server->start(worker_threads);   // on failure the methods stay pending: listen may be retried
    g.server = std::move(server);
    g.pending.clear();
    g.rules.clear();
    return int{ICP_OK};
  });
}

ICP_API const char* icp_listen_endpoint(void) {
  auto& g = globals();
  std::lock_guard lock(g.mutex);
  return g.server ? g.server->endpoint().c_str() : nullptr;
}

ICP_API int icp_configure(const char*) {
  return guarded([] { return fail(ICP_ERR_STATE, "icp_configure: available from Phase 5"); });
}

ICP_API void icp_shutdown(void) {
  try {
    auto& g = globals();
    icp::rpc::Server* server = nullptr;
    icp::rpc::ConnectionPool* pool = nullptr;
    icp::rpc::WorkerPool* callbacks = nullptr;
    {
      std::lock_guard lock(g.mutex);
      if (g.shut_down) return;
      g.shut_down = true;
      g.pending.clear();
      server = g.server.get();   // kept (stopped), so icp_listen_endpoint stays valid
      pool = g.pool.get();
      callbacks = g.callbacks.get();
    }
    // Outside the lock: running handlers may still call icp_* functions.
    if (server) {
      if (server->in_handler_thread()) {
        // Called from a handler of the default server, which cannot wait for itself.
        std::thread([server] {
          try {
            server->stop();
          } catch (...) {
          }
        }).detach();
      } else {
        server->stop();
      }
    }
    if (pool) pool->close_all();
    // Results still queued are delivered first. From a result callback the pool cannot
    // wait for itself: it keeps running then.
    if (callbacks && !callbacks->in_worker_thread()) callbacks->stop(true);
  } catch (...) {
    // icp_shutdown reports nothing; a failure here leaves threads running until exit.
  }
}

// ---- typed methods ------------------------------------------------------------

ICP_API int icp_method_signature(const icp_method_desc* desc, uint64_t* out_hash) {
  return guarded([&] {
    if (!out_hash) return fail(ICP_ERR_INVALID_ARG, "icp_method_signature: out_hash is NULL");
    *out_hash = 0;
    if (!desc) return fail(ICP_ERR_INVALID_ARG, "icp_method_signature: desc is NULL");
    *out_hash = icp::rpc::describe(*desc, false).signature;
    return int{ICP_OK};
  });
}

ICP_API int icp_server_register_typed(icp_server* server, const icp_method_desc* desc, icp_handler fn,
                                      void* user_data) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_register_typed: server is NULL");
    if (!desc) return fail(ICP_ERR_INVALID_ARG, "icp_server_register_typed: desc is NULL");
    auto typed = icp::rpc::describe(*desc, true);
    std::string name = typed.method;
    server->impl.add(icp::rpc::Method{std::move(name), fn, user_data, std::move(typed)});
    return int{ICP_OK};
  });
}

ICP_API int icp_serve_typed(const icp_method_desc* desc, icp_handler fn, void* user_data) {
  return guarded([&] {
    if (!desc) return fail(ICP_ERR_INVALID_ARG, "icp_serve_typed: desc is NULL");
    auto typed = icp::rpc::describe(*desc, true);
    std::string name = typed.method;
    return serve(icp::rpc::Method{std::move(name), fn, user_data, std::move(typed)});
  });
}

// ---- call chaining (Phase 3) ----------------------------------------------------

ICP_API icp_context* icp_context_get(void) {
  try {
    auto scope = icp::rpc::current_scope();
    return scope ? new icp_context{std::move(scope)} : nullptr;
  } catch (...) {   // out of memory
    return nullptr;
  }
}

ICP_API void icp_context_set(const icp_context* context) {
  icp::rpc::set_current_scope(context ? context->scope : nullptr);
}

ICP_API void icp_context_free(icp_context* context) { delete context; }

ICP_API int icp_context_info(const icp_context* context, char* trace, size_t trace_size, int* remaining_ms,
                             int* hop) {
  return guarded([&] {
    if (trace && trace_size) *trace = '\0';
    if (remaining_ms) *remaining_ms = -1;
    if (hop) *hop = 0;
    if (trace && !trace_size) return fail(ICP_ERR_INVALID_ARG, "icp_context_info: trace_size is 0");
    const auto scope = context ? context->scope : icp::rpc::current_scope();
    if (!scope) return fail(ICP_ERR_STATE, "icp_context_info: this thread is not handling a call");
    if (trace) {
      const std::size_t n = std::min(scope->trace.size(), trace_size - 1);
      std::memcpy(trace, scope->trace.data(), n);
      trace[n] = '\0';
    }
    if (remaining_ms && scope->deadline) {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(*scope->deadline -
                                                                              std::chrono::steady_clock::now())
                            .count();
      *remaining_ms = static_cast<int>(std::clamp<long long>(left, 0, INT_MAX));
    }
    if (hop) *hop = static_cast<int>(scope->hop);
    return int{ICP_OK};
  });
}

ICP_API icp_context* icp_context_create(int timeout_ms) {
  try {
    return new icp_context{icp::rpc::new_context(std::chrono::milliseconds(timeout_ms))};
  } catch (...) {   // out of memory
    return nullptr;
  }
}

ICP_API int icp_context_cancel(const icp_context* context) {
  return guarded([&] {
    const auto scope = scope_of(context);
    if (!scope) return fail(ICP_ERR_STATE, "icp_context_cancel: this thread is not handling a call");
    scope->cancel();
    return int{ICP_OK};
  });
}

ICP_API int icp_context_cancelled(const icp_context* context) {
  try {
    const auto scope = scope_of(context);
    return scope && scope->cancelled() ? 1 : 0;
  } catch (...) {
    return 0;
  }
}

ICP_API int icp_context_on_cancel(const icp_context* context, icp_cancel_cb on_cancel, void* user_data) {
  return guarded([&] {
    if (!on_cancel) return fail(ICP_ERR_INVALID_ARG, "icp_context_on_cancel: on_cancel is NULL");
    const auto scope = scope_of(context);
    if (!scope) return fail(ICP_ERR_STATE, "icp_context_on_cancel: this thread is not handling a call");
    // Cancelling runs on any thread, I/O threads included: the callback runs on a DLL
    // callback thread instead.
    scope->on_cancel([on_cancel, user_data](bool cancelled) {
      auto job = [on_cancel, user_data, cancelled] { on_cancel(cancelled ? 1 : 0, user_data); };
      auto* callbacks = callback_pool();
      if (!callbacks || !callbacks->post(job)) job();
    });
    return int{ICP_OK};
  });
}

ICP_API int icp_object_export(icp_reply* reply, void* object, icp_object_handler handler, icp_object_free on_free,
                              uint64_t* id_out) {
  return guarded([&] {
    if (!reply) return fail(ICP_ERR_INVALID_ARG, "icp_object_export: reply is NULL");
    if (!handler) return fail(ICP_ERR_INVALID_ARG, "icp_object_export: handler is NULL");
    if (!id_out) return fail(ICP_ERR_INVALID_ARG, "icp_object_export: id_out is NULL");
    *id_out = icp::rpc::export_object(*reply, object, handler, on_free);
    return int{ICP_OK};
  });
}

ICP_API int icp_server_revoke(icp_server* server, uint64_t id) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_revoke: server is NULL");
    if (!server->impl.revoke(id)) return fail(ICP_ERR_NOT_FOUND, "icp_server_revoke: " + icp::rpc::object_text(id) + " does not exist");
    return int{ICP_OK};
  });
}

ICP_API int icp_server_set_object_grace(icp_server* server, int grace_ms) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_set_object_grace: server is NULL");
    if (grace_ms < 0) return fail(ICP_ERR_INVALID_ARG, "icp_server_set_object_grace: grace_ms is negative");
    server->impl.set_object_grace(std::chrono::milliseconds(grace_ms));
    return int{ICP_OK};
  });
}

ICP_API int icp_server_object_count(const icp_server* server) {
  if (!server) return -1;
  try {
    return static_cast<int>(server->impl.object_count());
  } catch (...) {
    return -1;
  }
}

// ---- pipe access ------------------------------------------------------------

ICP_API int icp_server_set_pipe_access(icp_server* server, const char* accounts) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_set_pipe_access: server is NULL");
    server->impl.set_pipe_access(accounts ? accounts : "");
    return int{ICP_OK};
  });
}

// ---- TLS --------------------------------------------------------------------

ICP_API int icp_server_set_tls(icp_server* server, const icp_tls_config* config) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_set_tls: server is NULL");
    server->impl.set_tls(tls_config("icp_server_set_tls", config));
    return int{ICP_OK};
  });
}

ICP_API int icp_client_connect_tls(const char* endpoint, const icp_tls_config* config, const char* auth_token,
                                   int timeout_ms, icp_client** out) {
  return guarded([&] {
    if (!out) return fail(ICP_ERR_INVALID_ARG, "icp_client_connect_tls: out is NULL");
    *out = nullptr;
    const auto ep = parse(endpoint);
    if (!ep->tls) return fail(ICP_ERR_INVALID_ARG, "icp_client_connect_tls: the endpoint must be tls://");
    icp::transport::ClientOptions options;
    options.auth_token = auth_token ? auth_token : "";
    options.tls = icp::transport::TlsContext::create(tls_config("icp_client_connect_tls", config),
                                                     icp::transport::TlsContext::Role::Client);
    auto client = std::make_unique<icp_client>();
    client->state = std::make_shared<icp_client::State>(*ep, std::move(options));
    client->connect_timeout = std::chrono::milliseconds(timeout_ms);
    client->state->pool.get(client->state->endpoint, client->connect_timeout);   // fails like a connect
    *out = client.release();
    return int{ICP_OK};
  });
}

ICP_API int icp_set_tls(const icp_tls_config* config) {
  return guarded([&] {
    std::optional<icp::transport::TlsConfig> tls;
    std::shared_ptr<icp::transport::TlsContext> client_tls;
    if (config) {
      tls = tls_config("icp_set_tls", config);
      // The pool checks each server against the host of its endpoint, so its 'peers' stay empty.
      auto client_config = *tls;
      client_config.peers.clear();
      client_tls = icp::transport::TlsContext::create(client_config, icp::transport::TlsContext::Role::Client);
      (void)icp::transport::TlsContext::create(*tls, icp::transport::TlsContext::Role::Server);   // check it now
    }
    auto& g = globals();
    std::lock_guard lock(g.mutex);
    if (g.shut_down) return fail(ICP_ERR_STATE, "icp_set_tls: icp_shutdown was called");
    g.tls = std::move(tls);
    g.client_tls = client_tls;
    if (g.pool) g.pool->set_tls(std::move(client_tls));
    return int{ICP_OK};
  });
}

// ---- events -----------------------------------------------------------------

ICP_API int icp_context_caller(const icp_context* context, char* caller, size_t caller_size, char* origin,
                               size_t origin_size) {
  return guarded([&] {
    if (caller && caller_size) *caller = '\0';
    if (origin && origin_size) *origin = '\0';
    if ((caller && !caller_size) || (origin && !origin_size))
      return fail(ICP_ERR_INVALID_ARG, "icp_context_caller: a buffer size is 0");
    const auto scope = context ? context->scope : icp::rpc::current_scope();
    if (!scope) return fail(ICP_ERR_STATE, "icp_context_caller: this thread is not handling a call");
    auto copy = [](const std::string& text, char* out, std::size_t size) {
      if (!out) return true;
      if (text.size() >= size) return false;
      std::memcpy(out, text.c_str(), text.size() + 1);
      return true;
    };
    if (!copy(scope->caller, caller, caller_size))
      return fail(ICP_ERR_INVALID_ARG, "icp_context_caller: the caller's name needs " +
                                           std::to_string(scope->caller.size() + 1) + " bytes");
    if (!copy(scope->origin, origin, origin_size)) {
      if (caller) *caller = '\0';
      return fail(ICP_ERR_INVALID_ARG, "icp_context_caller: the origin needs " +
                                           std::to_string(scope->origin.size() + 1) + " bytes");
    }
    return int{ICP_OK};
  });
}

ICP_API int icp_server_allow(icp_server* server, const char* method, const char* names) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_allow: server is NULL");
    if (!method) return fail(ICP_ERR_INVALID_ARG, "icp_server_allow: method is NULL");
    server->impl.allow(method, names ? std::optional<std::string>(names) : std::nullopt);
    return int{ICP_OK};
  });
}

ICP_API int icp_allow(const char* method, const char* names) {
  return guarded([&] {
    if (!method) return fail(ICP_ERR_INVALID_ARG, "icp_allow: method is NULL");
    icp::rpc::Server::check_pattern(method);
    auto rule = names ? std::optional<std::string>(names) : std::nullopt;
    auto& g = globals();
    std::lock_guard lock(g.mutex);
    if (g.shut_down) return fail(ICP_ERR_STATE, "icp_allow: icp_shutdown was called");
    if (g.server)
      g.server->allow(method, rule);
    else
      g.rules.emplace_back(method, std::move(rule));
    return int{ICP_OK};
  });
}

ICP_API int icp_set_require_tls(int on) {
  icp::transport::set_require_tls(on != 0);
  return ICP_OK;
}

ICP_API int icp_server_publish(icp_server* server, const char* topic, const uint8_t* data, size_t len) {
  return guarded([&] {
    if (!server) return fail(ICP_ERR_INVALID_ARG, "icp_server_publish: server is NULL");
    if (!topic) return fail(ICP_ERR_INVALID_ARG, "icp_server_publish: topic is NULL");
    if (!data && len) return fail(ICP_ERR_INVALID_ARG, "icp_server_publish: data is NULL");
    server->impl.publish(topic, {data, len});
    return int{ICP_OK};
  });
}

ICP_API int icp_client_subscribe(icp_client* client, const char* topic, icp_event_cb callback, void* user_data) {
  return guarded([&] {
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_subscribe: client is NULL");
    if (!topic) return fail(ICP_ERR_INVALID_ARG, "icp_client_subscribe: topic is NULL");
    if (!callback) return fail(ICP_ERR_INVALID_ARG, "icp_client_subscribe: callback is NULL");
    auto& state = *client->state;
    std::shared_ptr<icp::rpc::Subscriptions> subscriptions;
    {
      std::lock_guard lock(state.subscriptions_mutex);
      if (!state.subscriptions) {
        const auto timeout = client->connect_timeout.count() > 0 ? client->connect_timeout : std::chrono::milliseconds(5000);
        // The event thread keeps the state (and its pool) alive until it ends.
        state.subscriptions = std::make_shared<icp::rpc::Subscriptions>(state.endpoint, state.pool, timeout, client->state);
      }
      subscriptions = state.subscriptions;
    }
    subscriptions->subscribe(topic, [callback, user_data](const std::string& t, std::span<const std::uint8_t> data,
                                                          std::uint64_t dropped) {
      callback(t.c_str(), data.data(), data.size(), dropped, user_data);
    });
    return int{ICP_OK};
  });
}

ICP_API int icp_client_unsubscribe(icp_client* client, const char* topic) {
  return guarded([&] {
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_unsubscribe: client is NULL");
    if (!topic) return fail(ICP_ERR_INVALID_ARG, "icp_client_unsubscribe: topic is NULL");
    std::shared_ptr<icp::rpc::Subscriptions> subscriptions;
    {
      std::lock_guard lock(client->state->subscriptions_mutex);
      subscriptions = client->state->subscriptions;
    }
    if (!subscriptions) return fail(ICP_ERR_NOT_FOUND, std::string("not subscribed to '") + topic + "'");
    subscriptions->unsubscribe(topic);
    return int{ICP_OK};
  });
}

}  // extern "C"
