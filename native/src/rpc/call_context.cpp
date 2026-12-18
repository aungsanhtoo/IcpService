// call_context.cpp - see call_context.hpp.

#include "rpc/call_context.hpp"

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
  thread_local std::mt19937_64 rng{std::random_device{}() ^
                                   static_cast<std::uint64_t>(CallScope::Clock::now().time_since_epoch().count())};
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(rng()));
  return buf;
}

}  // namespace

void CallScope::record(Failure failure) {
  std::lock_guard lock(mutex_);
  if (failures_.size() == kKeptFailures) failures_.erase(failures_.begin());
  failures_.push_back(std::move(failure));
}

std::optional<CallScope::Failure> CallScope::find(std::string_view text) const {
  std::lock_guard lock(mutex_);
  for (auto it = failures_.rbegin(); it != failures_.rend(); ++it)
    if (it->text == text) return *it;
  return std::nullopt;
}

std::shared_ptr<CallScope> current_scope() { return t_current; }

void set_current_scope(std::shared_ptr<CallScope> scope) { t_current = std::move(scope); }

std::shared_ptr<CallScope> scope_for_request(const std::optional<protocol::Context>& context,
                                             const std::string& method) {
  auto scope = std::make_shared<CallScope>();
  scope->method = method;
  if (context) {
    scope->trace = context->trace;
    scope->hop = context->hop;
    scope->origin = context->origin;
    if (context->dl_ms) scope->deadline = CallScope::Clock::now() + std::chrono::milliseconds(*context->dl_ms);
  }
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
    c.hop = parent->hop + 1;
    if (c.hop > kMaxHops)
      refuse(call, ICP_ERR_STATE,
             "cannot call '" + call.method + "': the call chain would be deeper than " + std::to_string(kMaxHops) +
                 " hops (a loop?); trace " + c.trace);
    if (parent->deadline) {
      const auto left =
          std::chrono::duration_cast<std::chrono::milliseconds>(*parent->deadline - CallScope::Clock::now());
      if (left.count() <= 0)
        refuse(call, ICP_ERR_TIMEOUT,
               "cannot call '" + call.method + "': the deadline of the call chain has passed; trace " + c.trace);
      call.timeout = timeout.count() < 0 ? left : std::min(timeout, left);
    }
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
  if (chain.empty()) {
    f.message = error;
    f.chain = {call.method};
  } else {
    f.message = message;
    f.chain = chain;
  }
  call.parent->record(std::move(f));
}

HandlerError handler_error(const CallScope* scope, const std::string& method, std::string text) {
  HandlerError e;
  if (scope) {
    if (auto failure = scope->find(text)) {   // the handler passed on an error of a call it made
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
