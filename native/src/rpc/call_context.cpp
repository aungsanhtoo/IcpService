// call_context.cpp - see call_context.hpp.

#include "rpc/call_context.hpp"

#include "transport/io_runtime.hpp"

#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>

#include <algorithm>
#include <cstdio>
#include <random>

namespace icp::rpc {

namespace {

thread_local std::shared_ptr<CallScope> t_current;

constexpr std::size_t kKeptFailures = 16;

// "←" (U+2190) between the methods of an error chain, as in the report.
constexpr std::string_view kArrow = " \xE2\x86\x90 ";

std::string new_trace_id() {
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(random_id()));
  return buf;
}

}  // namespace

std::uint64_t random_id() {
  thread_local std::mt19937_64 rng{std::random_device{}() ^
                                   static_cast<std::uint64_t>(CallScope::Clock::now().time_since_epoch().count())};
  for (;;)
    if (const std::uint64_t v = rng()) return v;
}

void CallScope::record(Failure failure) {
  if (parent) parent->record(failure);   // a context made inside a handler: the handler's error
  std::lock_guard lock(mutex_);
  if (failures_.size() == kKeptFailures) failures_.erase(failures_.begin());
  failures_.push_back(std::move(failure));
}

CallScope::~CallScope() {
  finish();
  if (parent && parent_token_) parent->remove_canceller(parent_token_);
  if (stop_timer_) stop_timer_();
}

bool CallScope::cancelled() const {
  return cancelled_.load() || (deadline && Clock::now() >= *deadline);
}

void CallScope::cancel() {
  std::vector<std::pair<std::uint64_t, std::function<void()>>> cancellers;
  std::vector<CancelCallback> callbacks;
  {
    std::lock_guard lock(mutex_);
    if (cancelled_) return;
    cancelled_ = true;
    cancellers.swap(cancellers_);
    callbacks.swap(callbacks_);
  }
  for (auto& [token, fn] : cancellers) {
    try {
      fn();
    } catch (...) {   // the others must still run
    }
  }
  for (auto& cb : callbacks) {
    try {
      cb(true);
    } catch (...) {
    }
  }
}

void CallScope::finish() {
  std::vector<CancelCallback> callbacks;
  std::function<void()> done;
  {
    std::lock_guard lock(mutex_);
    if (finished_) return;
    finished_ = true;
    callbacks.swap(callbacks_);
    done = std::move(on_finish);
  }
  for (auto& cb : callbacks) {
    try {
      cb(false);
    } catch (...) {
    }
  }
  if (done) done();
}

void CallScope::on_cancel(CancelCallback callback) {
  enum { Wait, Cancelled, Finished } state = Wait;
  bool arm = false;
  {
    std::lock_guard lock(mutex_);
    if (cancelled_) {
      state = Cancelled;
    } else if (finished_) {
      state = Finished;
    } else {
      callbacks_.push_back(std::move(callback));
      arm = deadline && !stop_timer_;
    }
  }
  if (state == Cancelled) return callback(true);
  if (state == Finished) return callback(false);
  if (deadline && Clock::now() >= *deadline) return cancel();   // runs the callback
  if (arm) arm_deadline_timer();
}

void CallScope::arm_deadline_timer() {
  auto runtime = transport::IoRuntime::shared();
  auto timer = std::make_shared<asio::steady_timer>(asio::make_strand(runtime->context()));
  {
    std::lock_guard lock(mutex_);
    if (stop_timer_ || finished_ || cancelled_) return;
    stop_timer_ = [timer] { asio::post(timer->get_executor(), [timer] { timer->cancel(); }); };
  }
  // 'weak': the timer must not keep the scope alive.
  std::weak_ptr<CallScope> weak = weak_from_this();
  asio::post(timer->get_executor(), [timer, runtime, weak, at = *deadline] {
    timer->expires_at(at);
    timer->async_wait([timer, runtime, weak](std::error_code ec) {
      if (ec) return;
      if (auto self = weak.lock()) self->cancel();
    });
  });
}

std::uint64_t CallScope::add_canceller(std::function<void()> cancel) {
  {
    std::lock_guard lock(mutex_);
    if (!cancelled_) {
      const std::uint64_t token = next_token_++;
      cancellers_.emplace_back(token, std::move(cancel));
      return token;
    }
  }
  cancel();   // already cancelled
  return 0;
}

void CallScope::remove_canceller(std::uint64_t token) {
  std::lock_guard lock(mutex_);
  std::erase_if(cancellers_, [token](const auto& c) { return c.first == token; });
}

std::optional<CallScope::Failure> CallScope::find(std::string_view text) const {
  std::lock_guard lock(mutex_);
  for (auto it = failures_.rbegin(); it != failures_.rend(); ++it)
    if (it->text == text) return *it;
  return std::nullopt;
}

std::shared_ptr<CallScope> new_context(std::chrono::milliseconds timeout) {
  auto scope = std::make_shared<CallScope>();
  const auto current = t_current;
  if (current) {
    scope->trace = current->trace;
    scope->caller = current->caller;
    scope->origin = current->origin;
    scope->hop = current->hop;
    scope->root = current->root;
    scope->method = current->method;
    scope->deadline = current->deadline;
    scope->parent = current;
  } else {
    scope->trace = new_trace_id();
    scope->root = true;
  }
  if (timeout.count() >= 0) {
    const auto at = CallScope::Clock::now() + timeout;
    if (!scope->deadline || at < *scope->deadline) scope->deadline = at;
  }
  if (current) {
    std::weak_ptr<CallScope> weak = scope;
    scope->parent_token_ = current->add_canceller([weak] {
      if (auto s = weak.lock()) s->cancel();
    });
  }
  return scope;
}

std::shared_ptr<CallScope> current_scope() { return t_current; }

void set_current_scope(std::shared_ptr<CallScope> scope) { t_current = std::move(scope); }

std::shared_ptr<CallScope> scope_for_request(const std::optional<protocol::Context>& context,
                                             const std::string& method, const std::string& caller) {
  auto scope = std::make_shared<CallScope>();
  scope->method = method;
  scope->caller = caller;
  if (context) {
    scope->trace = context->trace;
    scope->hop = context->hop;
    scope->origin = context->origin;
    if (context->dl_ms) scope->deadline = CallScope::Clock::now() + std::chrono::milliseconds(*context->dl_ms);
  }
  if (scope->origin.empty()) scope->origin = caller;
  if (scope->trace.empty()) scope->trace = new_trace_id();   // caller sent none (an older one)
  return scope;
}

int check_request(const CallScope& scope, std::string& error) {
  if (scope.hop > kMaxHops) {
    error = "call chain is deeper than " + std::to_string(kMaxHops) + " hops at '" + scope.method +
            "' (a loop?); trace " + scope.trace;
    return ICP_ERR_STATE;
  }
  if (scope.deadline && CallScope::Clock::now() >= *scope.deadline) {
    error = "the deadline of the call chain passed before '" + scope.method + "' could start; trace " + scope.trace;
    return ICP_ERR_TIMEOUT;
  }
  return ICP_OK;
}

namespace {

// Refuses a call: recorded in the caller's scope like a failed call, then thrown.
[[noreturn]] void refuse(const OutgoingCall& call, int status, std::string text) {
  record_result(call, status, text, {}, {});
  throw transport::TransportError(status, text);
}

}  // namespace

OutgoingCall prepare_call(std::string_view method, std::chrono::milliseconds timeout) {
  OutgoingCall call;
  call.method = std::string(method);
  call.parent = t_current;
  call.timeout = timeout;
  auto& c = call.context;
  if (const auto& parent = call.parent) {
    c.trace = parent->trace;
    c.origin = parent->origin;
    c.hop = parent->root ? 0 : parent->hop + 1;
    if (c.hop > kMaxHops)
      refuse(call, ICP_ERR_STATE,
             "cannot call '" + call.method + "': the call chain would be deeper than " + std::to_string(kMaxHops) +
                 " hops (a loop?); trace " + c.trace);
    if (parent->deadline) {
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(*parent->deadline - CallScope::Clock::now());
      call.deadline_bound = left.count() <= 0 || timeout.count() < 0 || left <= timeout;
      if (left.count() <= 0)
        refuse(call, ICP_ERR_TIMEOUT,
               "cannot call '" + call.method + "': the deadline of the call chain has passed; trace " + c.trace);
      call.timeout = timeout.count() < 0 ? left : std::min(timeout, left);
    }
    if (parent->cancel_requested())
      refuse(call, ICP_ERR_CANCELLED, "cannot call '" + call.method + "': the call chain was cancelled; trace " + c.trace);
  } else {
    c.trace = new_trace_id();
  }
  if (call.timeout.count() >= 0) c.dl_ms = call.timeout.count();
  return call;
}

void record_result(const OutgoingCall& call, int status, const std::string& error, const std::string& message,
                   const std::vector<std::string>& chain) {
  if (status == ICP_OK || !call.parent) return;
  CallScope::Failure f;
  f.text = error;
  f.deadline = status == ICP_ERR_TIMEOUT && call.deadline_bound;
  if (chain.empty()) {
    f.message = error;
    f.chain = {call.method};
  } else {
    f.message = message;
    f.chain = chain;
  }
  call.parent->record(std::move(f));
}

bool deadline_passed(const CallScope* scope) {
  return scope && scope->deadline && CallScope::Clock::now() >= *scope->deadline;
}

HandlerError handler_error(const CallScope* scope, const std::string& method, std::string text) {
  HandlerError e;
  if (deadline_passed(scope)) e.code = ICP_ERR_TIMEOUT;
  if (scope) {
    if (auto failure = scope->find(text)) {   // the handler passed on an error of a call it made
      if (failure->deadline) e.code = ICP_ERR_TIMEOUT;
      e.message = std::move(failure->message);
      e.chain.reserve(failure->chain.size() + 1);
      e.chain.push_back(method);
      e.chain.insert(e.chain.end(), failure->chain.begin(), failure->chain.end());
      return e;
    }
  }
  e.message = std::move(text);
  e.chain = {method};
  return e;
}

std::string render_error(const std::string& message, const std::vector<std::string>& chain) {
  if (chain.size() < 2) return message;
  std::string text;
  for (std::size_t i = 0; i < chain.size(); ++i) {
    if (i) text += kArrow;
    text += chain[i];
  }
  return text + ": " + message;
}

}  // namespace icp::rpc
