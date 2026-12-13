/* icpservice.h - public C interface of icpservice.dll (UTF-8 strings, x64).
 *
 * Phase 0 skeleton: version and error reporting only. The full interface
 * (servers, clients, icp_call, parameter descriptors) is added in Phase 1,
 * following Section 7 of the Analysis Report. Rules for this header:
 *   - only C types cross the boundary; no exceptions escape any function;
 *   - functions are only ever appended, existing signatures never change.
 */
#ifndef ICPSERVICE_H
#define ICPSERVICE_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
  #ifdef ICP_BUILD
    #define ICP_API __declspec(dllexport)
  #else
    #define ICP_API __declspec(dllimport)
  #endif
#else
  #define ICP_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef enum icp_status {
  ICP_OK = 0,
  ICP_ERR_INVALID_ARG = 1,
  ICP_ERR_TIMEOUT = 2,
  ICP_ERR_NOT_FOUND = 3,
  ICP_ERR_DISCONNECTED = 4,
  ICP_ERR_REMOTE = 5,
  ICP_ERR_PROTOCOL = 6,
  ICP_ERR_AUTH = 7,
  ICP_ERR_INTERNAL = 99
} icp_status;

/* Library version, for example "0.0.1". The string is static; never free it. */
ICP_API const char* icp_version(void);

/* Text of the last error on the calling thread, or "" if none. Valid until the
   next icp_* call on the same thread; never free it. */
ICP_API const char* icp_last_error(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* ICPSERVICE_H */
