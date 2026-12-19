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
//
// Deadlines: when the deadline of a chain passes, the caller sees ICP_ERR_TIMEOUT,
// whichever process noticed first. A handler's error is sent as ICP_ERR_TIMEOUT (with its
// text and chain) when the request's deadline has passed, or when the handler passes on
// the failure of a call that the deadline ended (its timeout was the deadline left).
//
// Cancellation (task 5): a scope can be cancelled: by its caller (a Cancel frame), when
// its caller's connection closes, when the server stops, by the application
// (icp_context_cancel), or by the scope it was made in. Cancelling ends every call
// still waiting in it with ICP_ERR_CANCELLED and runs the on_cancel callbacks. A scope
// also counts as cancelled once its deadline has passed.
#pragma once

#include "protocol/frame.hpp"
#include "transport/errors.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace icp::rpc {

// A random 64-bit number, never 0: trace IDs, client IDs, remote object IDs.
std::uint64_t random_id();

// Deepest hop a call may have; a deeper call is refused (loop protection).
inline constexpr std::uint32_t kMaxHops = 8;

struct CallScope : transport::CancelTarget, std::enable_shared_from_this<CallScope> {
  using Clock = std::chrono::steady_clock;

  CallScope() = default;
  CallScope(const CallScope&) = delete;
  CallScope& operator=(const CallScope&) = delete;
  ~CallScope() override;   // finish(), and leaves the parent

  std::string trace;
  std::optional<Clock::time_point> deadline;   // unset: no deadline
  std::uint32_t hop = 0;                       // the request's hop (see 'root')
  // Phase 5: the verified name of the direct caller of the request (see Session::identity;
  // "" over plain TCP), and the first caller of the chain as the callers say (informational:
  // only as trustworthy as the servers in between; never used for permissions).
  std::string caller;
  std::string origin;
  std::string method;                          // the method being handled
  // Made by the application outside any chain (icp_context_create): its calls start a
  // chain at hop 0 instead of hop + 1.
  bool root = false;
  // The scope this one was made in (icp_context_create inside a chain): cancelling it
  // cancels this one, and failures are recorded there too.
  std::shared_ptr<CallScope> parent;

  // ---- cancellation ----
  // Cancelled, or the deadline has passed.
  bool cancelled() const;
  // Cancelled explicitly (not only the deadline).
  bool cancel_requested() const { return cancelled_.load(); }
  // Idempotent. Runs the cancellers and the on_cancel callbacks on this thread.
  void cancel();
  // Runs exactly once: cancel(true) when the scope is cancelled (at once if it is), or
  // cancel(false) when it finishes first. With a deadline, a timer cancels the scope
  // when the deadline passes, so a waiting handler hears of it.
  using CancelCallback = std::function<void(bool cancelled)>;
  void on_cancel(CancelCallback callback);
  // The request is answered: callbacks still waiting run with false, then on_finish.
  void finish();
  std::function<void()> on_finish;   // set before the scope is shared (the server)

  std::uint64_t add_canceller(std::function<void()> cancel) override;
  void remove_canceller(std::uint64_t token) override;

  // A call made inside this scope that failed.
  struct Failure {
    std::string text;                  // the error text the handler saw
    std::string message;               // without the chain
    std::vector<std::string> chain;    // methods the error came through, outermost first
    bool deadline = false;             // the chain's deadline ended the call
  };
  void record(Failure failure);
  // The recorded failure whose text is 'text', if any.
  std::optional<Failure> find(std::string_view text) const;

 private:
  void arm_deadline_timer();

  mutable std::mutex mutex_;
  std::vector<Failure> failures_;   // the last few
  std::atomic<bool> cancelled_{false};
  bool finished_ = false;
  std::uint64_t next_token_ = 1;
  std::vector<std::pair<std::uint64_t, std::function<void()>>> cancellers_;
  std::vector<CancelCallback> callbacks_;
  std::function<void()> stop_timer_;   // set when the deadline timer is armed
  std::uint64_t parent_token_ = 0;     // our canceller in 'parent'

  friend std::shared_ptr<CallScope> new_context(std::chrono::milliseconds timeout);
};

// icp_context_create: a new cancellable scope. Inside a chain (this thread's current
// scope) it continues that chain and is cancelled with it; otherwise it starts a chain.
// 'timeout' (negative: none) can shorten the deadline.
std::shared_ptr<CallScope> new_context(std::chrono::milliseconds timeout);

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
// caller sent none) and the verified name of the caller (the origin when the caller sent
// none, at the start of a chain).
std::shared_ptr<CallScope> scope_for_request(const std::optional<protocol::Context>& context,
                                             const std::string& method, const std::string& caller = {});

// Why a request must not run: its hop is above the limit, or its deadline has passed.
// Returns ICP_OK, or the status and text of the error to reply.
int check_request(const CallScope& scope, std::string& error);

// Client side: the context of one outgoing call, made in the current scope.
struct OutgoingCall {
  protocol::Context context;
  std::chrono::milliseconds timeout{-1};   // the call's timeout, cut to the deadline left
  std::shared_ptr<CallScope> parent;       // the current scope when the call started
  std::string method;
  bool deadline_bound = false;             // 'timeout' is the deadline left in 'parent'
};

// Prepares a call with 'timeout' (negative: no limit). Throws TransportError when the
// chain is too deep (ICP_ERR_STATE) or its deadline has passed (ICP_ERR_TIMEOUT).
OutgoingCall prepare_call(std::string_view method, std::chrono::milliseconds timeout);

// Records a failed call in the scope it was made in (no-op on success or outside handlers).
void record_result(const OutgoingCall& call, int status, const std::string& error, const std::string& message,
                   const std::vector<std::string>& chain);

// The error a handler reports, with the chain of methods it came through, and its status:
// ICP_ERR_TIMEOUT when the chain's deadline caused it (see "Deadlines" above), else
// ICP_ERR_REMOTE.
struct HandlerError {
  std::string message;
  std::vector<std::string> chain;
  int code = ICP_ERR_REMOTE;
};

// True when the deadline of 'scope' has passed (false without a scope or a deadline).
bool deadline_passed(const CallScope* scope);
HandlerError handler_error(const CallScope* scope, const std::string& method, std::string text);

// Error text shown to a caller: "A <- B: message" for a chain of two or more methods.
std::string render_error(const std::string& message, const std::vector<std::string>& chain);

}  // namespace icp::rpc
