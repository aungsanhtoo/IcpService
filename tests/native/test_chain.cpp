// Phase 3, task 4: call chaining. Trace id, deadline and hop travel with every call a
// handler makes; the hop limit stops loops; errors show the methods they came through;
// icp_context_* carries a chain to another thread.

#include "icpservice.h"
#include "protocol/frame.hpp"
#include "rpc/call_context.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace {

const std::string kArrow = " \xE2\x86\x90 ";   // " <- " as U+2190

struct Result {
  int status = ICP_OK;
  std::string data;
  std::string error;
};

void collect(int status, const uint8_t* data, size_t len, void* user_data) {
  auto* r = static_cast<Result*>(user_data);
  r->status = status;
  r->data.assign(reinterpret_cast<const char*>(data), len);
  r->error = status == ICP_OK ? "" : icp_last_error();
}

// One-line call; works inside handlers and callbacks.
Result call(const std::string& peer, const char* method, const std::string& req, int timeout_ms) {
  Result r;
  icp_call(peer.c_str(), method, reinterpret_cast<const uint8_t*>(req.data()), req.size(), timeout_ms, collect, &r);
  return r;
}

int reply_text(icp_reply* reply, const std::string& text) {
  return icp_reply_set(reply, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// "trace hop remaining_ms" of this thread's chain.
std::string info_text() {
  char trace[64];
  int remaining = 0, hop = 0;
  if (icp_context_info(nullptr, trace, sizeof trace, &remaining, &hop) != ICP_OK) return "none";
  return std::string(trace) + " " + std::to_string(hop) + " " + std::to_string(remaining);
}

struct Info {
  std::string trace;
  int hop = -1;
  int remaining = 0;
};
std::vector<Info> parse_infos(const std::string& text) {   // "a b c;a b c;..."
  std::vector<Info> out;
  std::stringstream all(text);
  std::string part;
  while (std::getline(all, part, ';')) {
    std::stringstream one(part);
    Info i;
    one >> i.trace >> i.hop >> i.remaining;
    out.push_back(i);
  }
  return out;
}

std::size_t count_of(const std::string& text, const std::string& what) {
  std::size_t n = 0;
  for (auto p = text.find(what); p != std::string::npos; p = text.find(what, p + what.size())) ++n;
  return n;
}

// Something a handler saw, read by the test after the call.
struct Seen {
  std::mutex mutex;
  std::condition_variable cv;
  bool done = false;
  int status = ICP_OK;
  std::string text;
  Clock::duration took{};

  void set(int s, std::string t, Clock::duration d = {}) {
    std::lock_guard lock(mutex);
    status = s;
    text = std::move(t);
    took = d;
    done = true;
    cv.notify_all();
  }
  bool wait(std::chrono::milliseconds limit = 10s) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, limit, [&] { return done; });
  }
};

std::string g_peer;          // endpoint of the test server
Seen* g_seen = nullptr;      // set by tests that need it
std::atomic<int> g_runs{0};  // handler runs counted by some tests
std::atomic<int> g_slow_started{0};   // Slow handlers that have started

// Hop: req = number of further hops. Replies "info;info;..." from this hop down.
int hop_handler(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  const int left = len ? std::stoi(std::string(reinterpret_cast<const char*>(req), len)) : 0;
  std::string text = info_text();
  if (left > 0) {
    const Result r = call(g_peer, "Hop", std::to_string(left - 1), 10000);
    if (r.status != ICP_OK) return icp_reply_error(reply, r.error.c_str());
    text += ";" + r.data;
  }
  return reply_text(reply, text);
}

int info_handler(const uint8_t*, size_t, icp_reply* reply, void*) { return reply_text(reply, info_text()); }

int slow_handler(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  ++g_slow_started;
  std::this_thread::sleep_for(std::chrono::milliseconds(len ? req[0] * 10 : 0));
  return reply_text(reply, "slow");
}

int count_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  ++g_runs;
  return reply_text(reply, "counted");
}

// Calls Slow (2 s) with a 10 s timeout; reports what happened to g_seen.
int deadline_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  const auto start = Clock::now();
  const uint8_t two_seconds = 200;
  Result r;
  icp_call(g_peer.c_str(), "Slow", &two_seconds, 1, 10000, collect, &r);
  g_seen->set(r.status, r.error, Clock::now() - start);
  return icp_reply_error(reply, r.error.c_str());
}

// Calls Slow (2 s) with its own 100 ms timeout, shorter than the deadline; passes the error on.
int short_wait_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  const uint8_t two_seconds = 200;
  Result r;
  icp_call(g_peer.c_str(), "Slow", &two_seconds, 1, 100, collect, &r);
  return icp_reply_error(reply, r.error.c_str());
}

// Waits past its deadline, then calls.
int late_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  std::this_thread::sleep_for(500ms);
  const auto start = Clock::now();
  const Result r = call(g_peer, "Info", "", 10000);
  g_seen->set(r.status, r.error, Clock::now() - start);
  return icp_reply_error(reply, r.error.c_str());
}

// Calls itself and passes on the error: an endless loop without the hop limit.
int loop_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  ++g_runs;
  const Result r = call(g_peer, "Loop", "", 10000);
  return icp_reply_error(reply, r.error.c_str());
}

int detect_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  return icp_reply_error(reply, "model not loaded");
}

// req = the method to call; passes its error on unchanged.
int inspect_handler(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  const Result r = call(g_peer, std::string(reinterpret_cast<const char*>(req), len).c_str(), "", 10000);
  if (r.status != ICP_OK) return icp_reply_error(reply, r.error.c_str());
  return reply_text(reply, r.data);
}

int pass_on_handler(const uint8_t*, size_t, icp_reply* reply, void*) {   // Outer -> Inspect -> Detect
  const std::string next = "Detect";
  const Result r = call(g_peer, "Inspect", next, 10000);
  return icp_reply_error(reply, r.error.c_str());
}

int wrap_handler(const uint8_t*, size_t, icp_reply* reply, void*) {   // adds its own words
  const Result r = call(g_peer, "Detect", "", 10000);
  return icp_reply_error(reply, ("cannot inspect: " + r.error).c_str());
}

// Defers, calls Info asynchronously; the callback calls Info again and replies with
// "own;callback;nested" infos.
struct AsyncJob {
  icp_reply* reply;
  std::string own;
};
void async_done(int status, const uint8_t* data, size_t len, void* user_data) {
  auto* job = static_cast<AsyncJob*>(user_data);
  std::string text = job->own + ";" + info_text();
  if (status == ICP_OK) {
    text += ";" + std::string(reinterpret_cast<const char*>(data), len);
    const Result nested = call(g_peer, "Info", "", 10000);
    text += ";" + nested.data;
  }
  reply_text(job->reply, text);
  delete job;
}
int async_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  auto* job = new AsyncJob{nullptr, info_text()};
  if (int rc = icp_reply_defer(reply, &job->reply); rc != ICP_OK) {
    delete job;
    return rc;
  }
  if (icp_call_async(g_peer.c_str(), "Info", nullptr, 0, 10000, async_done, job) != ICP_OK) {
    icp_reply_error(job->reply, icp_last_error());
    delete job;
  }
  return ICP_OK;
}

// Reads its trace into a 5-byte buffer: "info;cut".
int small_buffer_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  icp_context* ctx = icp_context_get();
  char small[5] = "xxxx";
  int remaining = 0, hop = -1;
  const int rc = icp_context_info(ctx, small, sizeof small, &remaining, &hop);
  icp_context_free(ctx);
  return reply_text(reply, info_text() + ";" + std::to_string(rc) + " " + small + " " + std::to_string(hop) + " " +
                               std::to_string(remaining));
}

// Hands its chain to another thread, which calls Info.
int thread_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  icp_context* ctx = icp_context_get();
  std::string own = info_text(), other, after;
  std::thread worker([&] {
    other = info_text();   // a new thread is in no chain
    icp_context_set(ctx);
    other += ";" + call(g_peer, "Info", "", 10000).data;
    icp_context_set(nullptr);
    after = info_text();
  });
  worker.join();
  char trace[64];
  int hop = -1;
  const int rc = icp_context_info(ctx, trace, sizeof trace, nullptr, &hop);   // explicit context
  icp_context_free(ctx);
  return reply_text(reply, own + ";" + other + ";" + after + ";" + std::to_string(rc) + " " + trace + " " +
                               std::to_string(hop));
}

class Chain : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server_), ICP_OK);
    const struct {
      const char* name;
      icp_handler fn;
    } methods[] = {{"Hop", hop_handler},         {"Info", info_handler},     {"Slow", slow_handler},
                   {"Count", count_handler},     {"Deadline", deadline_handler}, {"Late", late_handler},
                   {"Loop", loop_handler},       {"Detect", detect_handler}, {"Inspect", inspect_handler},
                   {"PassOn", pass_on_handler},  {"Wrap", wrap_handler},     {"Async", async_handler},
                   {"Thread", thread_handler},   {"SmallBuffer", small_buffer_handler},
                   {"ShortWait", short_wait_handler}};
    for (const auto& m : methods) ASSERT_EQ(icp_server_register(server_, m.name, m.fn, nullptr), ICP_OK);
    // Nested blocking calls each hold a worker: the loop test needs nine at once.
    ASSERT_EQ(icp_server_start(server_, 16), ICP_OK);
    g_peer = icp_server_endpoint(server_);
  }
  static void TearDownTestSuite() {
    icp_server_destroy(server_);
    server_ = nullptr;
  }
  void SetUp() override {
    g_runs = 0;
    g_seen = &seen_;
  }
  void TearDown() override { g_seen = nullptr; }

  static icp_server* server_;
  Seen seen_;
};
icp_server* Chain::server_ = nullptr;

}  // namespace

// ---- rules, without a server -----------------------------------------------------

TEST(ChainRules, FirstCallStartsATrace) {
  ASSERT_EQ(icp::rpc::current_scope(), nullptr);
  const auto a = icp::rpc::prepare_call("M", 1500ms);
  const auto b = icp::rpc::prepare_call("M", -1ms);
  EXPECT_EQ(a.context.trace.size(), 16u);
  EXPECT_NE(a.context.trace, b.context.trace);
  EXPECT_EQ(a.context.hop, 0u);
  EXPECT_EQ(a.context.dl_ms, 1500);
  EXPECT_EQ(a.timeout, 1500ms);
  EXPECT_FALSE(b.context.dl_ms);   // no limit: no deadline
  EXPECT_EQ(a.parent, nullptr);
}

TEST(ChainRules, CallInsideAScopeContinuesIt) {
  auto scope = icp::rpc::scope_for_request(icp::protocol::Context{"abc", 1000, 3, "pc-a/ui", std::nullopt}, "M");
  icp::rpc::ScopeGuard guard(scope);
  const auto shorter = icp::rpc::prepare_call("N", 200ms);
  EXPECT_EQ(shorter.context.trace, "abc");
  EXPECT_EQ(shorter.context.hop, 4u);
  EXPECT_EQ(shorter.context.origin, "pc-a/ui");
  EXPECT_EQ(shorter.timeout, 200ms);   // own timeout is shorter than the time left
  const auto longer = icp::rpc::prepare_call("N", 5000ms);
  EXPECT_LE(longer.timeout, 1000ms);   // cut to the time left
  EXPECT_GT(longer.timeout, 500ms);
  EXPECT_EQ(longer.context.dl_ms, longer.timeout.count());
  const auto unlimited = icp::rpc::prepare_call("N", -1ms);
  EXPECT_LE(unlimited.timeout, 1000ms);
  EXPECT_GE(unlimited.timeout.count(), 0);
}

TEST(ChainRules, ScopeGuardRestoresThePreviousScope) {
  auto outer = icp::rpc::scope_for_request(std::nullopt, "Outer");
  EXPECT_EQ(outer->trace.size(), 16u);   // a caller without context still gets a trace
  EXPECT_EQ(outer->hop, 0u);
  EXPECT_FALSE(outer->deadline);
  {
    icp::rpc::ScopeGuard a(outer);
    {
      icp::rpc::ScopeGuard b(icp::rpc::scope_for_request(std::nullopt, "Inner"));
      EXPECT_EQ(icp::rpc::current_scope()->method, "Inner");
    }
    EXPECT_EQ(icp::rpc::current_scope(), outer);
  }
  EXPECT_EQ(icp::rpc::current_scope(), nullptr);
}

TEST(ChainRules, DeadlineFailuresBecomeTimeouts) {
  auto scope = icp::rpc::scope_for_request(icp::protocol::Context{"abc", 1000, 3, "", std::nullopt}, "M");
  icp::rpc::ScopeGuard guard(scope);
  // A nested call whose timeout is the deadline left: its timeout is the chain's.
  const auto bound = icp::rpc::prepare_call("N", -1ms);
  EXPECT_TRUE(bound.deadline_bound);
  icp::rpc::record_result(bound, ICP_ERR_TIMEOUT, "no reply A", "no reply A", {});
  auto e = icp::rpc::handler_error(scope.get(), "M", "no reply A");
  EXPECT_EQ(e.code, ICP_ERR_TIMEOUT);
  EXPECT_EQ(e.message, "no reply A");
  EXPECT_EQ(e.chain, (std::vector<std::string>{"M", "N"}));
  // Its own, shorter timeout: the chain still has time, so a plain remote error.
  const auto own = icp::rpc::prepare_call("N", 200ms);
  EXPECT_FALSE(own.deadline_bound);
  icp::rpc::record_result(own, ICP_ERR_TIMEOUT, "no reply B", "no reply B", {});
  EXPECT_EQ(icp::rpc::handler_error(scope.get(), "M", "no reply B").code, ICP_ERR_REMOTE);
  EXPECT_EQ(icp::rpc::handler_error(scope.get(), "M", "model not loaded").code, ICP_ERR_REMOTE);
  EXPECT_EQ(icp::rpc::handler_error(nullptr, "M", "no reply A").code, ICP_ERR_REMOTE);
  // Any error after the request's deadline passed: a timeout (a handler the deadline cancelled).
  auto late = icp::rpc::scope_for_request(icp::protocol::Context{"t", 0, 1, "", std::nullopt}, "M");
  EXPECT_EQ(icp::rpc::handler_error(late.get(), "M", "cancelled").code, ICP_ERR_TIMEOUT);
}

TEST(ChainRules, RequestsBeyondTheLimitsAreRefused) {
  std::string error;
  auto deep = icp::rpc::scope_for_request(icp::protocol::Context{"t", std::nullopt, 9, "", std::nullopt}, "M");
  EXPECT_EQ(icp::rpc::check_request(*deep, error), ICP_ERR_STATE);
  EXPECT_NE(error.find("deeper than 8 hops"), std::string::npos) << error;
  auto last = icp::rpc::scope_for_request(icp::protocol::Context{"t", std::nullopt, 8, "", std::nullopt}, "M");
  EXPECT_EQ(icp::rpc::check_request(*last, error), ICP_OK);
  auto late = icp::rpc::scope_for_request(icp::protocol::Context{"t", 0, 1, "", std::nullopt}, "M");
  EXPECT_EQ(icp::rpc::check_request(*late, error), ICP_ERR_TIMEOUT);
  EXPECT_NE(error.find("deadline"), std::string::npos) << error;

  icp::rpc::ScopeGuard guard(last);
  try {
    icp::rpc::prepare_call("N", 1000ms);
    FAIL() << "a call from hop 8 must be refused";
  } catch (const icp::transport::TransportError& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_STATE);
  }
}

TEST(ChainRules, ErrorTextShowsTheChain) {
  EXPECT_EQ(icp::rpc::render_error("offline", {}), "offline");
  EXPECT_EQ(icp::rpc::render_error("offline", {"A"}), "offline");
  EXPECT_EQ(icp::rpc::render_error("model not loaded", {"Inspect", "Detect"}),
            "Inspect" + kArrow + "Detect: model not loaded");
}

TEST(ChainRules, ErrorChainOnTheWire) {
  const icp::protocol::ErrorInfo with{ICP_ERR_REMOTE, "model not loaded", {"Inspect", "Detect"}};
  icp::protocol::ErrorInfo back;
  ASSERT_EQ(icp::protocol::decode_error(icp::protocol::encode_error(with), back), icp::protocol::Error::None);
  EXPECT_EQ(back, with);
  const icp::protocol::ErrorInfo without{ICP_ERR_REMOTE, "offline", {}};
  const auto bytes = icp::protocol::encode_error(without);
  EXPECT_EQ(bytes[0], 0x82);   // map of 2, as before task 4
  ASSERT_EQ(icp::protocol::decode_error(bytes, back), icp::protocol::Error::None);
  EXPECT_EQ(back, without);
}

// ---- through real calls ------------------------------------------------------------

TEST_F(Chain, TraceAndHopPassAlong) {
  const Result r = call(g_peer, "Hop", "3", 5000);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  const auto infos = parse_infos(r.data);
  ASSERT_EQ(infos.size(), 4u) << r.data;
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(infos[i].trace, infos[0].trace) << r.data;
    EXPECT_EQ(infos[i].hop, i) << r.data;
    EXPECT_LE(infos[i].remaining, 5000);
    EXPECT_GT(infos[i].remaining, 0);
    if (i) {
      EXPECT_LE(infos[i].remaining, infos[i - 1].remaining) << r.data;   // shrinks at each hop
    }
  }
  EXPECT_EQ(infos[0].trace.size(), 16u);
  const Result again = call(g_peer, "Hop", "0", 5000);
  EXPECT_NE(parse_infos(again.data).at(0).trace, infos[0].trace);   // a new chain, a new trace
}

TEST_F(Chain, CallerWithoutTimeoutSendsNoDeadline) {
  const Result r = call(g_peer, "Hop", "1", -1);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  const auto infos = parse_infos(r.data);
  ASSERT_EQ(infos.size(), 2u);
  EXPECT_EQ(infos[0].remaining, -1);
  EXPECT_LE(infos[1].remaining, 10000);   // the nested call's own timeout
  EXPECT_GT(infos[1].remaining, 0);
}

TEST_F(Chain, DeadlineCutsTheTimeoutOfNestedCalls) {
  const auto start = Clock::now();
  const Result r = call(g_peer, "Deadline", "", 500);
  // The handler's nested call times out a little before this one, so its error reply
  // ("Deadline <- Slow: no reply ...") may arrive first: a timeout too.
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT) << r.error;
  EXPECT_LT(Clock::now() - start, 1500ms);
  ASSERT_TRUE(seen_.wait());
  EXPECT_EQ(seen_.status, ICP_ERR_TIMEOUT) << seen_.text;   // not the 2 s of Slow
  EXPECT_LT(seen_.took, 1500ms);
}

TEST_F(Chain, OwnShortTimeoutStaysARemoteError) {
  // The nested call timed out on its own 100 ms while the caller had 5 s left.
  const Result r = call(g_peer, "ShortWait", "", 5000);
  EXPECT_EQ(r.status, ICP_ERR_REMOTE) << r.error;
  EXPECT_NE(r.error.find("ShortWait"), std::string::npos) << r.error;
  EXPECT_NE(r.error.find("Slow: no reply"), std::string::npos) << r.error;
}

TEST_F(Chain, NoTimeLeftFailsAtOnce) {
  const Result r = call(g_peer, "Late", "", 200);
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT);
  ASSERT_TRUE(seen_.wait());
  EXPECT_EQ(seen_.status, ICP_ERR_TIMEOUT);
  EXPECT_NE(seen_.text.find("deadline of the call chain has passed"), std::string::npos) << seen_.text;
  EXPECT_LT(seen_.took, 100ms);   // never sent
}

TEST_F(Chain, ServerSkipsARequestWhoseDeadlinePassed) {
  icp_server* single = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &single), ICP_OK);
  ASSERT_EQ(icp_server_register(single, "Slow", slow_handler, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_register(single, "Count", count_handler, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(single, 1), ICP_OK);
  const std::string peer = icp_server_endpoint(single);
  g_slow_started = 0;
  std::thread busy([&] {
    const uint8_t half_second = 50;
    Result r;
    icp_call(peer.c_str(), "Slow", &half_second, 1, 5000, collect, &r);
  });
  // Slow holds the only worker (waiting for it, not a fixed time: busy CI machines)
  for (int i = 0; i < 1000 && g_slow_started == 0; ++i) std::this_thread::sleep_for(5ms);
  ASSERT_EQ(g_slow_started.load(), 1);
  const Result r = call(peer, "Count", "", 150);
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT);
  busy.join();
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(g_runs.load(), 0);   // waited past its deadline: never started
  icp_server_destroy(single);
}

TEST_F(Chain, LoopStopsAfterEightHops) {
  const Result r = call(g_peer, "Loop", "", 10000);
  EXPECT_EQ(r.status, ICP_ERR_REMOTE);
  EXPECT_NE(r.error.find("deeper than 8 hops"), std::string::npos) << r.error;
  EXPECT_EQ(g_runs.load(), 9);   // hops 0 to 8
  EXPECT_EQ(count_of(r.error, kArrow), 9u) << r.error;   // nine handlers and the refused call
}

TEST_F(Chain, ErrorShowsWhereItCameFrom) {
  const Result one = call(g_peer, "Detect", "", 5000);
  EXPECT_EQ(one.status, ICP_ERR_REMOTE);
  EXPECT_EQ(one.error, "model not loaded");   // a single hop: unchanged

  const Result two = call(g_peer, "Inspect", "Detect", 5000);
  EXPECT_EQ(two.status, ICP_ERR_REMOTE);
  EXPECT_EQ(two.error, "Inspect" + kArrow + "Detect: model not loaded");

  const Result three = call(g_peer, "PassOn", "", 5000);
  EXPECT_EQ(three.error, "PassOn" + kArrow + "Inspect" + kArrow + "Detect: model not loaded");

  const Result wrapped = call(g_peer, "Wrap", "", 5000);
  EXPECT_EQ(wrapped.error, "cannot inspect: model not loaded");   // its own text: no chain
}

TEST_F(Chain, ErrorOfANestedCallThatFailedLocally) {
  const Result r = call(g_peer, "Inspect", "NoSuchMethod", 5000);
  EXPECT_EQ(r.status, ICP_ERR_REMOTE);
  EXPECT_EQ(r.error, "Inspect" + kArrow + "NoSuchMethod: unknown method 'NoSuchMethod'");
}

TEST_F(Chain, AsyncResultRunsInTheChain) {
  const Result r = call(g_peer, "Async", "", 5000);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  const auto infos = parse_infos(r.data);   // handler; callback; async Info; nested Info
  ASSERT_EQ(infos.size(), 4u) << r.data;
  for (const auto& i : infos) EXPECT_EQ(i.trace, infos[0].trace) << r.data;
  EXPECT_EQ(infos[0].hop, 0);
  EXPECT_EQ(infos[1].hop, 0);   // the callback is in the handler's chain
  EXPECT_EQ(infos[2].hop, 1);
  EXPECT_EQ(infos[3].hop, 1);
}

TEST_F(Chain, ContextCarriedToAnotherThread) {
  const Result r = call(g_peer, "Thread", "", 5000);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  // own; "none" (new thread); Info from that thread; "none" after leaving; explicit info
  std::vector<std::string> parts;
  std::stringstream all(r.data);
  for (std::string p; std::getline(all, p, ';');) parts.push_back(p);
  ASSERT_EQ(parts.size(), 5u) << r.data;
  const auto own = parse_infos(parts[0]).at(0);
  EXPECT_EQ(parts[1], "none");
  const auto other = parse_infos(parts[2]).at(0);
  EXPECT_EQ(other.trace, own.trace);
  EXPECT_EQ(other.hop, 1);
  EXPECT_EQ(parts[3], "none");
  EXPECT_EQ(parts[4], "0 " + own.trace + " 0");
}

TEST(ChainContext, InfoOutsideAHandler) {
  EXPECT_EQ(icp_context_get(), nullptr);
  char trace[8] = "x";
  int remaining = 7, hop = 7;
  EXPECT_EQ(icp_context_info(nullptr, trace, sizeof trace, &remaining, &hop), ICP_ERR_STATE);
  EXPECT_STREQ(trace, "");
  EXPECT_EQ(remaining, -1);
  EXPECT_EQ(hop, 0);
  EXPECT_EQ(icp_context_info(nullptr, trace, 0, nullptr, nullptr), ICP_ERR_INVALID_ARG);
  icp_context_set(nullptr);
  icp_context_free(nullptr);
}

TEST_F(Chain, TraceIsCutToTheBuffer) {
  const Result r = call(g_peer, "SmallBuffer", "", 2000);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  const auto pos = r.data.find(';');
  ASSERT_NE(pos, std::string::npos) << r.data;
  const auto own = parse_infos(r.data.substr(0, pos)).at(0);
  std::stringstream cut(r.data.substr(pos + 1));
  int rc = -1, hop = -1, remaining = 0;
  std::string small;
  cut >> rc >> small >> hop >> remaining;
  EXPECT_EQ(rc, ICP_OK);
  EXPECT_EQ(small, own.trace.substr(0, 4));
  EXPECT_EQ(hop, 0);
  EXPECT_GT(remaining, 1000);
  EXPECT_LE(remaining, 2000);
}
