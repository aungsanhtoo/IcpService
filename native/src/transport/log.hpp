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

}  // namespace icp::transport
