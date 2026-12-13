// c_api.cpp - exported C functions of icpservice.dll.
// Every export catches all exceptions and reports them through icp_last_error().
//
// Implemented: basics, server, reply, client, signature hash and typed registration
// (Phase 1, task 4). icp_call, icp_serve, icp_serve_typed and icp_listen follow in
// task 5; until then they return ICP_ERR_INTERNAL with "not implemented yet".

#include "icpservice.h"

#include "rpc/server.hpp"
#include "rpc/signature.hpp"
#include "transport/client.hpp"
#include "transport/endpoint.hpp"
#include "transport/errors.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef ICP_VERSION_STRING
#error "ICP_VERSION_STRING must be defined by the build"
#endif

struct icp_server {
  icp_server(icp::transport::Endpoint endpoint, icp::rpc::ServerOptions options)
      : impl(std::move(endpoint), std::move(options)) {}
  icp::rpc::Server impl;
};

struct icp_client {
  std::shared_ptr<icp::transport::Client> impl;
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

int not_implemented(const char* function) noexcept {
  return fail(ICP_ERR_INTERNAL, std::string(function) + ": not implemented yet");
}

// Parses an endpoint string; throws TransportError(ICP_ERR_INVALID_ARG) if invalid.
std::optional<icp::transport::Endpoint> parse(const char* text) {
  if (!text) throw icp::transport::TransportError(ICP_ERR_INVALID_ARG, "endpoint is NULL");
  std::string error;
  auto ep = icp::transport::parse_endpoint(text, &error);
  if (!ep) throw icp::transport::TransportError(ICP_ERR_INVALID_ARG, error);
  return ep;
}

int check_request(const char* function, const char* method, const uint8_t* req, size_t req_len) {
  if (!method || !*method) return fail(ICP_ERR_INVALID_ARG, std::string(function) + ": method is NULL or empty");
  if (!req && req_len > 0) return fail(ICP_ERR_INVALID_ARG, std::string(function) + ": req is NULL");
  return ICP_OK;
}

}  // namespace

extern "C" {

// ---- basics -----------------------------------------------------------------

ICP_API const char* icp_version(void) { return ICP_VERSION_STRING; }

ICP_API const char* icp_last_error(void) { return g_last_error.c_str(); }

ICP_API void icp_set_logger(icp_log_cb, int, void*) {}

ICP_API void icp_buffer_free(uint8_t* buf) { std::free(buf); }

// ---- server -----------------------------------------------------------------

ICP_API int icp_server_create(const char* endpoint, const char* auth_token, icp_server** out) {
  return guarded([&] {
    if (!out) return fail(ICP_ERR_INVALID_ARG, "icp_server_create: out is NULL");
    *out = nullptr;
    const auto ep = parse(endpoint);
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
      return fail(ICP_ERR_STATE, "icp_reply_set: the reply was already set");
    if (len > reply->max_payload)
      return fail(ICP_ERR_INVALID_ARG, "icp_reply_set: reply of " + std::to_string(len) +
                                           " bytes exceeds the maximum of " + std::to_string(reply->max_payload));
    reply->payload.assign(data, data + len);
    reply->state = icp_reply::State::Result;
    return int{ICP_OK};
  });
}

ICP_API int icp_reply_error(icp_reply* reply, const char* message) {
  return guarded([&] {
    if (!reply) return fail(ICP_ERR_INVALID_ARG, "icp_reply_error: reply is NULL");
    if (reply->state != icp_reply::State::Empty)
      return fail(ICP_ERR_STATE, "icp_reply_error: the reply was already set");
    reply->error = message ? message : "";
    reply->state = icp_reply::State::Error;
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
    client->impl = icp::transport::Client::connect(*ep, std::move(options), std::chrono::milliseconds(timeout_ms));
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

    auto result = client->impl->call(method, {req, req_len}, std::chrono::milliseconds(timeout_ms));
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

ICP_API int icp_client_notify(icp_client* client, const char* method, const uint8_t* req, size_t req_len) {
  return guarded([&] {
    if (!client) return fail(ICP_ERR_INVALID_ARG, "icp_client_notify: client is NULL");
    if (const int rc = check_request("icp_client_notify", method, req, req_len); rc != ICP_OK) return rc;
    std::string error;
    const int rc = client->impl->notify(method, {req, req_len}, &error);
    return rc == ICP_OK ? rc : fail(rc, std::move(error));
  });
}

ICP_API void icp_client_destroy(icp_client* client) {
  if (!client) return;
  try {
    client->impl->close();
  } catch (...) {
  }
  delete client;
}

// ---- one-line calls -----------------------------------------------------------

ICP_API int icp_call(const char*, const char*, const uint8_t*, size_t, int,
                     icp_result_cb, void*) {
  return guarded([] { return not_implemented("icp_call"); });
}

ICP_API int icp_serve(const char*, icp_handler, void*) {
  return guarded([] { return not_implemented("icp_serve"); });
}

ICP_API int icp_listen(const char*, int) {
  return guarded([] { return not_implemented("icp_listen"); });
}

ICP_API int icp_configure(const char*) {
  return guarded([] { return fail(ICP_ERR_STATE, "icp_configure: available from Phase 5"); });
}

ICP_API void icp_shutdown(void) {}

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

ICP_API int icp_serve_typed(const icp_method_desc*, icp_handler, void*) {
  return guarded([] { return not_implemented("icp_serve_typed"); });
}

}  // extern "C"
