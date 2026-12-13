// c_api.cpp - exported C functions of icpservice.dll.
// Every export catches all exceptions and reports them through icp_last_error().

#include "icpservice.h"

#include <string>

#ifndef ICP_VERSION_STRING
#error "ICP_VERSION_STRING must be defined by the build"
#endif

namespace {

thread_local std::string g_last_error;

}  // namespace

extern "C" {

ICP_API const char* icp_version(void) { return ICP_VERSION_STRING; }

ICP_API const char* icp_last_error(void) { return g_last_error.c_str(); }

}  // extern "C"
