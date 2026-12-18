// errors.hpp - error type of the transport layer, carrying an icp_status code.
#pragma once

#include "icpservice.h"

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

namespace icp::transport {

// Something calls are cancelled through: a call chain (rpc::CallScope). A call made in it
// registers a canceller, which the target runs once when it is cancelled.
class CancelTarget {
 public:
  virtual ~CancelTarget() = default;
  // Runs 'cancel' when the target is cancelled, at once if it already is (then returns 0).
  // Returns a token for remove_canceller.
  virtual std::uint64_t add_canceller(std::function<void()> cancel) = 0;
  virtual void remove_canceller(std::uint64_t token) = 0;
};

class TransportError : public std::runtime_error {
 public:
  TransportError(int status, const std::string& message) : std::runtime_error(message), status_(status) {}
  int status() const noexcept { return status_; }

 private:
  int status_;
};

// Result of one call: status ICP_OK with the reply payload, or an error status and text.
struct CallResult {
  int status = ICP_OK;
  std::vector<std::uint8_t> payload;
  std::string error;                  // the text shown to the caller
  // Errors from a handler (call chaining): the text without the chain, and the methods
  // the error came through, outermost first. Empty for other errors.
  std::string message;
  std::vector<std::string> chain;
};

// True for the codes a peer may legitimately send in an Error frame.
inline bool is_known_status(int code) {
  return (code >= ICP_ERR_INVALID_ARG && code <= ICP_ERR_CANCELLED) || code == ICP_ERR_INTERNAL;
}

}  // namespace icp::transport
