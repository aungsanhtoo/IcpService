/* Compiles icpservice.h as plain C (C11) and checks basic facts the bindings copy:
   C# and Python mirror these enum values and struct sizes. Linked into the gtest
   program and called from test_c_api.cpp. */
#include "icpservice.h"

#include <stddef.h>

/* Every exported function, taken by address, so a missing export fails at link time.
   Built at run time: addresses of DLL imports are not constant expressions (C4232). */
size_t icp_test_c_export_count(void) {
  const void* const exports[] = {
  (const void*)&icp_version,          (const void*)&icp_last_error,
  (const void*)&icp_set_logger,       (const void*)&icp_buffer_free,
  (const void*)&icp_server_create,    (const void*)&icp_server_register,
  (const void*)&icp_server_start,     (const void*)&icp_server_endpoint,
  (const void*)&icp_server_stop,      (const void*)&icp_server_destroy,
  (const void*)&icp_reply_set,        (const void*)&icp_reply_error,
  (const void*)&icp_client_connect,   (const void*)&icp_client_call,
  (const void*)&icp_client_notify,    (const void*)&icp_client_destroy,
  (const void*)&icp_call,             (const void*)&icp_serve,
  (const void*)&icp_listen,           (const void*)&icp_configure,
  (const void*)&icp_shutdown,         (const void*)&icp_method_signature,
  (const void*)&icp_server_register_typed, (const void*)&icp_serve_typed,
  (const void*)&icp_listen_endpoint,
  };
  size_t count = 0;
  for (size_t i = 0; i < sizeof exports / sizeof exports[0]; ++i)
    if (exports[i] != NULL) ++count;
  return count;
}

/* Layout facts for x64 (8-byte pointers, 4-byte enums). */
size_t icp_test_c_param_desc_size(void) { return sizeof(icp_param_desc); }
size_t icp_test_c_method_desc_size(void) { return sizeof(icp_method_desc); }
int icp_test_c_status_internal(void) { return ICP_ERR_INTERNAL; }
