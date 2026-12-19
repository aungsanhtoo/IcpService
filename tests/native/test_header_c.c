/* Compiles icpservice.h as plain C (C11) and checks basic facts the bindings copy:
   C# and Python mirror these enum values and struct sizes. Linked into the gtest
   program and called from test_c_api.cpp. */
#include "icpservice.h"

#include <stddef.h>

/* Every exported function, taken by address, so a missing export fails at link time.
   Built at run time: addresses of DLL imports are not constant expressions (C4232).
   Stored as generic function pointers: ISO C has no conversion to void*. */
typedef void (*icp_any_fn)(void);

size_t icp_test_c_export_count(void) {
  const icp_any_fn exports[] = {
  (icp_any_fn)&icp_version,          (icp_any_fn)&icp_last_error,
  (icp_any_fn)&icp_set_logger,       (icp_any_fn)&icp_buffer_free,
  (icp_any_fn)&icp_server_create,    (icp_any_fn)&icp_server_register,
  (icp_any_fn)&icp_server_start,     (icp_any_fn)&icp_server_endpoint,
  (icp_any_fn)&icp_server_stop,      (icp_any_fn)&icp_server_destroy,
  (icp_any_fn)&icp_reply_set,        (icp_any_fn)&icp_reply_error,
  (icp_any_fn)&icp_client_connect,   (icp_any_fn)&icp_client_call,
  (icp_any_fn)&icp_client_notify,    (icp_any_fn)&icp_client_destroy,
  (icp_any_fn)&icp_call,             (icp_any_fn)&icp_serve,
  (icp_any_fn)&icp_listen,           (icp_any_fn)&icp_configure,
  (icp_any_fn)&icp_shutdown,         (icp_any_fn)&icp_method_signature,
  (icp_any_fn)&icp_server_register_typed, (icp_any_fn)&icp_serve_typed,
  (icp_any_fn)&icp_listen_endpoint,  (icp_any_fn)&icp_client_call_async,
  (icp_any_fn)&icp_call_async,     (icp_any_fn)&icp_reply_defer,
  (icp_any_fn)&icp_set_heartbeat,
  (icp_any_fn)&icp_context_get,
  (icp_any_fn)&icp_context_set,
  (icp_any_fn)&icp_context_free,
  (icp_any_fn)&icp_context_info,
  (icp_any_fn)&icp_context_create,
  (icp_any_fn)&icp_context_cancel,
  (icp_any_fn)&icp_context_cancelled,
  (icp_any_fn)&icp_context_on_cancel,
  (icp_any_fn)&icp_object_export,
  (icp_any_fn)&icp_server_revoke,
  (icp_any_fn)&icp_server_set_object_grace,
  (icp_any_fn)&icp_server_object_count,
  (icp_any_fn)&icp_server_publish,
  (icp_any_fn)&icp_client_subscribe,
  (icp_any_fn)&icp_client_unsubscribe,
  (icp_any_fn)&icp_server_set_pipe_access,
  (icp_any_fn)&icp_server_set_tls,
  (icp_any_fn)&icp_client_connect_tls,
  (icp_any_fn)&icp_set_tls,
  (icp_any_fn)&icp_context_caller,
  (icp_any_fn)&icp_server_allow,
  (icp_any_fn)&icp_allow,
  (icp_any_fn)&icp_set_require_tls,
  };
  size_t count = 0;
  for (size_t i = 0; i < sizeof exports / sizeof exports[0]; ++i)
    if (exports[i] != NULL) ++count;
  return count;
}

/* Layout facts for x64 (8-byte pointers, 4-byte enums). */
size_t icp_test_c_param_desc_size(void) { return sizeof(icp_param_desc); }
size_t icp_test_c_method_desc_size(void) { return sizeof(icp_method_desc); }
size_t icp_test_c_tls_config_size(void) { return sizeof(icp_tls_config); }
int icp_test_c_status_internal(void) { return ICP_ERR_INTERNAL; }
