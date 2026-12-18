// call_context.hpp - call chaining (Phase 3, task 4; report Sections 25.3 to 25.5).
//
// Every request a server handles gets a CallScope: its trace id, its deadline, its depth
// in the chain (hop) and the original caller. While the handler runs, the scope is the
// "current" scope of the worker thread, and calls the handler makes from that thread
// carry it on: same trace id, the deadline that is left, hop + 1. Results of
// asynchronous calls are delivered with the scope of the call that started them, so a
// continuation can call on. Bindings whose code resumes on other threads (C# await,
// Python asyncio) take the scope with icp_context_get and set it around their calls.
//
// Errors: a call that fails inside a handler is recorded in the handler's scope. When
// the handler then fails with the same text, the server reports the whole chain of
// methods the error came through ("Inspect <- Detect: model not loaded").
#pragma once

#include "protocol/frame.hpp"
#include "transport/errors.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace icp::rpc {

// Deepest hop a call may have; a deeper call is refused (loop protection).
inline constexpr std::uint32_t kMaxHops = 8;

struct CallScope {
  using Clock = std::chrono::steady_clock;

  std::string trace;
  std::optional<Clock::time_point> deadline;   // unset: no deadline
  std::uint32_t hop = 0;                       // 0 for a call made outside any handler
  std::string origin;                          // original caller identity (Phase 5)
  std::string method;                          // the method being handled

  // A call made inside this scope that failed.
  struct Failure {
    std::string text;                  // the error text the handler saw
    std::string message;               // without the chain
    std::vector<std::string> chain;    // methods the error came through, outermost first
  };
  void record(Failure failure);
  // The recorded failure whose text is 'text', if any.
  std::optional<Failure> find(std::string_view text) const;

 private:
  mutable std::mutex mutex_;
  std::vector<Failure> failures_;   // the last few
};

// The current scope of this thread (nullptr outside handlers).
std::shared_ptr<CallScope> current_scope();
void set_current_scope(std::shared_ptr<CallScope> scope);

// Sets the current scope for a block and restores the previous one.
class ScopeGuard {
 public:
  explicit ScopeGuard(std::shared_ptr<CallScope> scope) : previous_(current_scope()) {
    set_current_scope(std::move(scope));
  }
  ~ScopeGuard() { set_current_scope(std::move(previous_)); }
  ScopeGuard(const ScopeGuard&) = delete;
  ScopeGuard& operator=(const ScopeGuard&) = delete;

 private:
  std::shared_ptr<CallScope> previous_;
};

// Server side: the scope of a request, from its context block (or a new trace when the
// caller sent none).
std::shared_ptr<CallScope> scope_for_request(const std::optional<protocol::Context>& context,
                                             const std::string& method);

// Why a request must not run: its hop is above the limit, or its deadline has passed.
// Returns ICP_OK, or the status and text of the error to reply.
int check_request(const CallScope& scope, std::string& error);

// Client side: the context of one outgoing call, made in the current scope.
struct OutgoingCall {
  protocol::Context context;
  std::chrono::milliseconds timeout{-1};   // the call's timeout, cut to the deadline left
  std::shared_ptr<CallScope> parent;       // the current scope when the call started
  std::string method;
};

// Prepares a call with 'timeout' (negative: no limit). Throws TransportError when the
// chain is too deep (ICP_ERR_STATE) or its deadline has passed (ICP_ERR_TIMEOUT).
OutgoingCall prepare_call(std::string_view method, std::chrono::milliseconds timeout);

// Records a failed call in the scope it was made in (no-op on success or outside handlers).
void record_result(const OutgoingCall& call, int status, const std::string& error, const std::string& message,
                   const std::vector<std::string>& chain);

// The error a handler reports, with the chain of methods it came through.
struct HandlerError {
  std::string message;
  std::vector<std::string> chain;
};
HandlerError handler_error(const CallScope* scope, const std::string& method, std::string text);

// Error text shown to a caller: "A <- B: message" for a chain of two or more methods.
std::string render_error(const std::string& message, const std::vector<std::string>& chain);

}  // namespace icp::rpc
