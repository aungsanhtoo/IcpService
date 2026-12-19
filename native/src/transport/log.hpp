// log.hpp - the library's log (icp_set_logger). Thread-safe; cheap when nobody listens.
//
// Messages are for operators: connections refused (token, TLS, allowlist), connections
// closed for silence or protocol errors, servers listening unencrypted on a network.
// Payloads are never logged.
#pragma once

#include "icpservice.h"

#include <string>

namespace icp::transport {

// Sets the receiver (nullptr: logging off) and the lowest level passed to it.
void set_logger(icp_log_cb cb, int min_level, void* user_data);

// True when a message of 'level' would be passed on: build expensive texts only then.
bool log_enabled(int level);

// Passes 'message' to the receiver if one is set and 'level' is high enough. Never throws;
// the receiver runs on the calling thread, outside any lock of the library.
void log(int level, const std::string& message);

// An audit line (Phase 5): "audit: <event> peer=<peer> caller=<caller> method=<method>
// reason="<reason>"", fields left out when empty; a value with spaces or quotes is quoted
// (" and \ escaped). Refusals and denied calls at ICP_LOG_WARN, connects and disconnects
// at ICP_LOG_INFO. Built only when that level is logged.
void audit(int level, const char* event, const std::string& peer, const std::string& caller,
           const std::string& method = {}, const std::string& reason = {});

}  // namespace icp::transport
