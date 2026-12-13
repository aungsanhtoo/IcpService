// c_api.cpp - exported C functions of icpservice.dll.
// Every export catches all exceptions and reports them through icp_last_error().
//
// Phase 1, task 1: the full interface is exported; functions not yet implemented
// return ICP_ERR_INTERNAL with "not implemented yet" and are filled in by the
// following tasks (see Doc/Phase1_C_API.md).

#include "icpservice.h"

#include <cstdlib>
#include <exception>
#include <string>

#ifndef ICP_VERSION_STRING
#error "ICP_VERSION_STRING must be defined by the build"
#endif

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
  } catch (const std::exception& ex) {
    return fail(ICP_ERR_INTERNAL, ex.what());
  } catch (...) {
    return fail(ICP_ERR_INTERNAL, "unknown exception");
  }
}

int not_implemented(const char* function) noexcept {
  return fail(ICP_ERR_INTERNAL, std::string(function) + ": not implemented yet");
}

}  // namespace

extern "C" {

// ---- basics -----------------------------------------------------------------

ICP_API const char* icp_version(void) { return ICP_VERSION_STRING; }

ICP_API const char* icp_last_error(void) { return g_last_error.c_str(); }

ICP_API void icp_set_logger(icp_log_cb, int, void*) {}

ICP_API void icp_buffer_free(uint8_t* buf) { std::free(buf); }

// ---- server -----------------------------------------------------------------

ICP_API int icp_server_create(const char*, const char*, icp_server** out) {
  return guarded([&] {
    if (out) *out = nullptr;
    return not_implemented("icp_server_create");
  });
}

ICP_API int icp_server_register(icp_server*, const char*, icp_handler, void*) {
  return guarded([] { return not_implemented("icp_server_register"); });
}

ICP_API int icp_server_start(icp_server*, int) {
  return guarded([] { return not_implemented("icp_server_start"); });
}

ICP_API const char* icp_server_endpoint(icp_server*) { return nullptr; }

ICP_API int icp_server_stop(icp_server*) {
  return guarded([] { return not_implemented("icp_server_stop"); });
}

ICP_API void icp_server_destroy(icp_server*) {}

ICP_API int icp_reply_set(icp_reply*, const uint8_t*, size_t) {
  return guarded([] { return not_implemented("icp_reply_set"); });
}

ICP_API int icp_reply_error(icp_reply*, const char*) {
  return guarded([] { return not_implemented("icp_reply_error"); });
}

// ---- client -----------------------------------------------------------------

ICP_API int icp_client_connect(const char*, const char*, int, icp_client** out) {
  return guarded([&] {
    if (out) *out = nullptr;
    return not_implemented("icp_client_connect");
  });
}

ICP_API int icp_client_call(icp_client*, const char*, const uint8_t*, size_t,
                            uint8_t** resp, size_t* resp_len, int) {
  return guarded([&] {
    if (resp) *resp = nullptr;
    if (resp_len) *resp_len = 0;
    return not_implemented("icp_client_call");
  });
}

ICP_API int icp_client_notify(icp_client*, const char*, const uint8_t*, size_t) {
  return guarded([] { return not_implemented("icp_client_notify"); });
}

ICP_API void icp_client_destroy(icp_client*) {}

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

ICP_API int icp_method_signature(const icp_method_desc*, uint64_t* out_hash) {
  return guarded([&] {
    if (out_hash) *out_hash = 0;
    return not_implemented("icp_method_signature");
  });
}

ICP_API int icp_server_register_typed(icp_server*, const icp_method_desc*, icp_handler,
                                      void*) {
  return guarded([] { return not_implemented("icp_server_register_typed"); });
}

ICP_API int icp_serve_typed(const icp_method_desc*, icp_handler, void*) {
  return guarded([] { return not_implemented("icp_serve_typed"); });
}

}  // extern "C"
