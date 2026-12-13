// icp.hpp - header-only C++ wrapper over the C interface.
// Exceptions are used only on the C++ side, never across the DLL boundary.
// Phase 0 skeleton: version only; client, server, icp::call and icp::serve follow in Phase 1.
#pragma once

#include "icpservice.h"

#include <string>

namespace icp {

inline std::string version() { return icp_version(); }

inline std::string last_error() { return icp_last_error(); }

}  // namespace icp
