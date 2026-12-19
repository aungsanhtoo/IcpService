// Phase 3, task 5: cancellation. icp_context_create / _cancel / _cancelled / _on_cancel,
// the Cancel frame, and the requests a server cancels by itself (deadline, closed
// connection, server stop).

#include "icpservice.h"
#include "protocol/frame.hpp"
#include "rpc/call_context.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using icp::protocol::Frame;
using icp::protocol::FrameType;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

// Something to wait for across threads.
struct Signal {
  std::mutex mutex;
  std::condition_variable cv;
  int count = 0;
  int value = 0;
  void set(int v = 1) {
    std::lock_guard lock(mutex);
    value = v;
    ++count;
    cv.notify_all();
  }
  bool wait(std::chrono::milliseconds limit = 5s, int n = 1) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, limit, [&] { return count >= n; });
  }
};

struct Result {
  Signal done;
  int status = -1;
  std::string error;
  Clock::time_point at;
  static void cb(int status, const uint8_t*, size_t, void* user_data) {
    auto* r = static_cast<Result*>(user_data);
    r->status = status;
    r->error = status == ICP_OK ? "" : icp_last_error();
    r->at = Clock::now();
    r->done.set();
  }
};

std::string g_peer;
Signal* g_saw_cancel = nullptr;   // set by the handlers below when they see the cancel
Signal* g_started = nullptr;      // set when a handler starts
std::atomic<int> g_slow_started{0};   // Slow handlers that have started
std::atomic<int> g_runs{0};

// Waits up to 5 s for its context to be cancelled; reports whether it was.
int wait_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  ++g_runs;
  if (g_started) g_started->set();
  const auto until = Clock::now() + 5s;
  while (Clock::now() < until && !icp_context_cancelled(nullptr)) std::this_thread::sleep_for(5ms);
  const int seen = icp_context_cancelled(nullptr);
  if (g_saw_cancel && seen) g_saw_cancel->set();
  return icp_reply_error(reply, seen ? "stopped: cancelled" : "not cancelled");
}

// Calls the method named in its request with a long timeout and passes on the result.
int relay_handler(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  Result r;
  const std::string next(reinterpret_cast<const char*>(req), len);
  const std::string rest = next == "Middle" ? "Wait" : "";
  icp_call(g_peer.c_str(), next.c_str(), reinterpret_cast<const uint8_t*>(rest.data()), rest.size(), 10000, Result::cb,
           &r);
  return icp_reply_error(reply, r.error.c_str());
}

int count_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  ++g_runs;
  return icp_reply_set(reply, nullptr, 0);
}

int slow_handler(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  ++g_slow_started;
  std::this_thread::sleep_for(std::chrono::milliseconds(len ? req[0] * 10 : 0));
  return icp_reply_set(reply, nullptr, 0);
}

// Defers its reply and finishes it from its on_cancel callback.
struct DeferJob {
  icp_reply* reply = nullptr;
};
Signal* g_callback = nullptr;   // value: the 'cancelled' argument
void finish_on_cancel(int cancelled, void* user_data) {
  auto* job = static_cast<DeferJob*>(user_data);
  icp_reply_error(job->reply, cancelled ? "cancelled" : "finished");
  delete job;
  if (g_callback) g_callback->set(cancelled);
}
int defer_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  if (g_started) g_started->set();
  auto* job = new DeferJob;
  if (int rc = icp_reply_defer(reply, &job->reply); rc != ICP_OK) {
    delete job;
    return rc;
  }
  if (icp_context_on_cancel(nullptr, finish_on_cancel, job) != ICP_OK) {
    icp_reply_error(job->reply, icp_last_error());
    delete job;
  }
  return ICP_OK;
}

// Registers a callback and answers at once: the callback runs with 0.
void note_callback(int cancelled, void*) {
  if (g_callback) g_callback->set(cancelled);
}
int answer_handler(const uint8_t*, size_t, icp_reply* reply, void*) {
  EXPECT_EQ(icp_context_on_cancel(nullptr, note_callback, nullptr), ICP_OK);
  return icp_reply_set(reply, nullptr, 0);
}

// Starts an asynchronous call to 'method' in 'ctx'.
void call_in(icp_context* ctx, const std::string& peer, const char* method, Result& r, int timeout_ms = 10000) {
  icp_context_set(ctx);
  ASSERT_EQ(icp_call_async(peer.c_str(), method, nullptr, 0, timeout_ms, Result::cb, &r), ICP_OK);
  icp_context_set(nullptr);
}

icp_server* start_server(int workers) {
  icp_server* s = nullptr;
  EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  const struct {
    const char* name;
    icp_handler fn;
  } methods[] = {{"Wait", wait_handler},   {"Relay", relay_handler},   {"Middle", relay_handler},
                 {"Count", count_handler}, {"Slow", slow_handler},     {"Defer", defer_handler},
                 {"Answer", answer_handler}};
  for (const auto& m : methods) EXPECT_EQ(icp_server_register(s, m.name, m.fn, nullptr), ICP_OK);
  EXPECT_EQ(icp_server_start(s, workers), ICP_OK);
  return s;
}

class Cancel : public ::testing::Test {
 protected:
  void SetUp() override {
    g_runs = 0;
    g_saw_cancel = &saw_cancel_;
    g_started = &started_;
    g_callback = &callback_;
    server_ = start_server(8);
    g_peer = icp_server_endpoint(server_);
  }
  void TearDown() override {
    icp_server_destroy(server_);
    g_saw_cancel = nullptr;
    g_started = nullptr;
    g_callback = nullptr;
  }
  icp_server* server_ = nullptr;
  Signal saw_cancel_, started_, callback_;
};

// A server written with raw sockets that completes the handshake without announcing
// "cancel", then records the frame types it gets and never answers.
class OldServer {
 public:
  OldServer() : acceptor_(io_, {asio::ip::make_address("127.0.0.1"), 0}) {
    acceptor_.async_accept([this](std::error_code ec, asio::ip::tcp::socket s) {
      if (ec) return;
      socket_ = std::make_unique<asio::ip::tcp::socket>(std::move(s));
      read();
    });
    thread_ = std::thread([this] { io_.run(); });
  }
  ~OldServer() {
    io_.stop();
    thread_.join();
  }
  std::string endpoint() const { return "tcp://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()); }
  std::vector<FrameType> types() {
    std::lock_guard lock(mutex_);
    return types_;
  }

 private:
  void read() {
    asio::async_read(*socket_, asio::buffer(header_), [this](std::error_code ec, std::size_t) {
      if (ec || icp::protocol::decode_header(header_, h_) != icp::protocol::Error::None) return;
      body_.resize(h_.body_size());
      asio::async_read(*socket_, asio::buffer(body_), [this](std::error_code ec2, std::size_t) {
        if (ec2) return;
        Frame f;
        if (icp::protocol::decode_body(h_, body_, f) != icp::protocol::Error::None) return;
        {
          std::lock_guard lock(mutex_);
          types_.push_back(f.type);
        }
        if (f.type == FrameType::Handshake) {
          Frame reply;
          reply.type = FrameType::Handshake;
          reply.payload = icp::protocol::encode_hello({});   // no "cancel"
          auto bytes = std::make_shared<Bytes>(icp::protocol::encode(reply));
          asio::async_write(*socket_, asio::buffer(*bytes), [bytes](std::error_code, std::size_t) {});
        }
        read();
      });
    });
  }
  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  std::unique_ptr<asio::ip::tcp::socket> socket_;
  Bytes header_ = Bytes(icp::protocol::kHeaderSize);
  icp::protocol::Header h_;
  Bytes body_;
  std::mutex mutex_;
  std::vector<FrameType> types_;
  std::thread thread_;
};

}  // namespace

// ---- rules, without a server ---------------------------------------------------------

TEST(CancelRules, CancelFrameAndHandshakeKey) {
  Frame f;
  f.type = FrameType::Cancel;
  f.request_id = 42;
  const auto bytes = icp::protocol::encode(f);
  icp::protocol::Header h;
  ASSERT_EQ(icp::protocol::decode_header(bytes, h), icp::protocol::Error::None);
  Frame back;
  ASSERT_EQ(icp::protocol::decode_body(h, std::span(bytes).subspan(icp::protocol::kHeaderSize), back),
            icp::protocol::Error::None);
  EXPECT_EQ(back.type, FrameType::Cancel);
  EXPECT_EQ(back.request_id, 42u);
  f.request_id = 0;
  EXPECT_THROW(icp::protocol::encode(f), std::invalid_argument);   // a cancel names its request

  icp::protocol::Hello hello;
  icp::protocol::Hello read;
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(hello), read), icp::protocol::Error::None);
  EXPECT_FALSE(read.cancel);
  hello.cancel = true;
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(hello), read), icp::protocol::Error::None);
  EXPECT_TRUE(read.cancel);
}

TEST(CancelRules, CallbacksRunExactlyOnce) {
  auto scope = icp::rpc::scope_for_request(std::nullopt, "M");
  int cancelled = 0, finished = 0, cancellers = 0;
  scope->on_cancel([&](bool c) { c ? ++cancelled : ++finished; });
  const auto token = scope->add_canceller([&] { ++cancellers; });
  EXPECT_NE(token, 0u);
  EXPECT_FALSE(scope->cancelled());
  scope->cancel();
  scope->cancel();   // idempotent
  scope->finish();
  EXPECT_TRUE(scope->cancelled());
  EXPECT_EQ(cancelled, 1);
  EXPECT_EQ(finished, 0);
  EXPECT_EQ(cancellers, 1);
  scope->on_cancel([&](bool c) { c ? ++cancelled : ++finished; });   // late: at once
  EXPECT_EQ(cancelled, 2);
  EXPECT_EQ(scope->add_canceller([&] { ++cancellers; }), 0u);         // late: at once
  EXPECT_EQ(cancellers, 2);

  auto other = icp::rpc::scope_for_request(std::nullopt, "N");
  other->on_cancel([&](bool c) { c ? ++cancelled : ++finished; });
  const auto removed = other->add_canceller([&] { ++cancellers; });
  other->remove_canceller(removed);
  other->finish();
  other->cancel();   // after finishing: the callback has run already
  EXPECT_EQ(finished, 1);
  EXPECT_EQ(cancelled, 2);
  EXPECT_EQ(cancellers, 2);   // removed before the cancel
}

TEST(CancelRules, ContextsMadeInAChainAreCancelledWithIt) {
  auto handler = icp::rpc::scope_for_request(icp::protocol::Context{"abc", 5000, 2, "", std::nullopt}, "M");
  icp::rpc::ScopeGuard in(handler);
  auto child = icp::rpc::new_context(-1ms);
  EXPECT_EQ(child->trace, "abc");
  EXPECT_EQ(child->hop, 2u);
  EXPECT_EQ(child->deadline, handler->deadline);
  auto shorter = icp::rpc::new_context(100ms);
  EXPECT_LT(*shorter->deadline, *handler->deadline);
  {
    icp::rpc::ScopeGuard in_child(child);
    EXPECT_EQ(icp::rpc::prepare_call("N", 1000ms).context.hop, 3u);   // same level as the handler
  }
  handler->cancel();
  EXPECT_TRUE(child->cancel_requested());
  EXPECT_TRUE(shorter->cancel_requested());
  icp::rpc::ScopeGuard in_child(child);
  try {
    icp::rpc::prepare_call("N", 1000ms);
    FAIL() << "a call in a cancelled context must be refused";
  } catch (const icp::transport::TransportError& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_CANCELLED);
  }
}

TEST(CancelRules, ContextOutsideAChainStartsOne) {
  auto root = icp::rpc::new_context(-1ms);
  EXPECT_TRUE(root->root);
  EXPECT_EQ(root->trace.size(), 16u);
  EXPECT_FALSE(root->deadline);
  icp::rpc::ScopeGuard in(root);
  const auto call = icp::rpc::prepare_call("N", 1000ms);
  EXPECT_EQ(call.context.hop, 0u);
  EXPECT_EQ(call.context.trace, root->trace);
}

TEST(CancelRules, DeadlineCancelsAWaitingCallback) {
  auto scope = icp::rpc::scope_for_request(icp::protocol::Context{"t", 200, 0, "", std::nullopt}, "M");
  Signal fired;
  const auto start = Clock::now();
  scope->on_cancel([&](bool c) { fired.set(c ? 1 : 2); });
  ASSERT_TRUE(fired.wait(5s));
  EXPECT_EQ(fired.value, 1);
  EXPECT_GE(Clock::now() - start, 150ms);
  EXPECT_TRUE(scope->cancelled());
}

// ---- through real calls --------------------------------------------------------------

TEST_F(Cancel, AsyncCallEndsAtOnceAndTheHandlerHearsOfIt) {
  icp_context* ctx = icp_context_create(-1);
  ASSERT_NE(ctx, nullptr);
  Result r;
  call_in(ctx, g_peer, "Wait", r);
  ASSERT_TRUE(started_.wait());
  const auto cancelled_at = Clock::now();
  EXPECT_EQ(icp_context_cancel(ctx), ICP_OK);
  ASSERT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_CANCELLED);
  EXPECT_NE(r.error.find("was cancelled"), std::string::npos) << r.error;
  EXPECT_LT(r.at - cancelled_at, 500ms);
  EXPECT_TRUE(saw_cancel_.wait(2s));   // the server's handler stopped
  EXPECT_EQ(icp_context_cancelled(ctx), 1);
  icp_context_free(ctx);
}

TEST_F(Cancel, BlockingCallOnAClientHandle) {
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(g_peer.c_str(), nullptr, 5000, &client), ICP_OK);
  icp_context* ctx = icp_context_create(-1);
  int status = -1;
  std::thread caller([&] {
    icp_context_set(ctx);
    uint8_t* resp = nullptr;
    size_t len = 0;
    status = icp_client_call(client, "Wait", nullptr, 0, &resp, &len, 10000);
    icp_context_set(nullptr);
  });
  ASSERT_TRUE(started_.wait());
  icp_context_cancel(ctx);
  caller.join();
  EXPECT_EQ(status, ICP_ERR_CANCELLED);
  EXPECT_TRUE(saw_cancel_.wait(2s));
  icp_context_free(ctx);
  icp_client_destroy(client);
}

TEST_F(Cancel, CallsInACancelledContextFailAtOnce) {
  icp_context* ctx = icp_context_create(-1);
  icp_context_cancel(ctx);
  icp_context_set(ctx);
  Result r;
  EXPECT_EQ(icp_call(g_peer.c_str(), "Count", nullptr, 0, 5000, Result::cb, &r), ICP_ERR_CANCELLED);
  EXPECT_EQ(icp_call_async(g_peer.c_str(), "Count", nullptr, 0, 5000, Result::cb, &r), ICP_ERR_CANCELLED);
  icp_context_set(nullptr);
  EXPECT_EQ(g_runs.load(), 0);
  icp_context_free(ctx);
}

TEST_F(Cancel, CancelTravelsDownTheChain) {
  icp_context* ctx = icp_context_create(-1);
  Result r;
  icp_context_set(ctx);
  const std::string next = "Middle";   // Relay -> Middle -> Wait
  ASSERT_EQ(icp_call_async(g_peer.c_str(), "Relay", reinterpret_cast<const uint8_t*>(next.data()), next.size(), 10000,
                           Result::cb, &r),
            ICP_OK);
  icp_context_set(nullptr);
  ASSERT_TRUE(started_.wait());   // Wait, two hops down, is running
  icp_context_cancel(ctx);
  EXPECT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_CANCELLED);
  EXPECT_TRUE(saw_cancel_.wait(2s));   // the innermost handler heard of it
  icp_context_free(ctx);
}

TEST_F(Cancel, DeferredHandlerIsToldThroughItsCallback) {
  icp_context* ctx = icp_context_create(-1);
  Result r;
  call_in(ctx, g_peer, "Defer", r);
  ASSERT_TRUE(started_.wait());
  icp_context_cancel(ctx);
  ASSERT_TRUE(callback_.wait(2s));
  EXPECT_EQ(callback_.value, 1);
  ASSERT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_CANCELLED);
  icp_context_free(ctx);
}

TEST_F(Cancel, CallbackRunsWithZeroWhenTheReplyIsSent) {
  Result r;
  icp_call(g_peer.c_str(), "Answer", nullptr, 0, 5000, Result::cb, &r);
  EXPECT_EQ(r.status, ICP_OK) << r.error;
  ASSERT_TRUE(callback_.wait(2s));
  EXPECT_EQ(callback_.value, 0);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(callback_.count, 1);   // exactly once
}

TEST_F(Cancel, DeadlineCancelsADeferredHandler) {
  Result r;
  const auto start = Clock::now();
  icp_call(g_peer.c_str(), "Defer", nullptr, 0, 300, Result::cb, &r);
  // The caller's timer and the server's deadline end at about the same time: either the
  // call times out here, or the handler's "cancelled" reply arrives first (busy machines).
  EXPECT_TRUE(r.status == ICP_ERR_TIMEOUT || (r.status == ICP_ERR_REMOTE && r.error == "cancelled"))
      << r.status << " " << r.error;
  ASSERT_TRUE(callback_.wait(3s));
  EXPECT_EQ(callback_.value, 1);
  EXPECT_LT(Clock::now() - start, 2s);
}

TEST_F(Cancel, ClosedConnectionCancelsItsRequests) {
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(g_peer.c_str(), nullptr, 5000, &client), ICP_OK);
  Result r;
  ASSERT_EQ(icp_client_call_async(client, "Wait", nullptr, 0, 10000, Result::cb, &r), ICP_OK);
  ASSERT_TRUE(started_.wait());
  icp_client_destroy(client);
  EXPECT_TRUE(saw_cancel_.wait(2s));
  EXPECT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_DISCONNECTED);
}

TEST_F(Cancel, StoppingServerCancelsRunningHandlers) {
  Result r;
  ASSERT_EQ(icp_call_async(g_peer.c_str(), "Wait", nullptr, 0, 10000, Result::cb, &r), ICP_OK);
  ASSERT_TRUE(started_.wait());
  const auto start = Clock::now();
  EXPECT_EQ(icp_server_stop(server_), ICP_OK);   // waits for the handler, which stops at once
  EXPECT_LT(Clock::now() - start, 2s);
  EXPECT_TRUE(saw_cancel_.wait(1s));
  EXPECT_TRUE(r.done.wait(2s));
}

TEST_F(Cancel, RequestCancelledWhileQueuedNeverRuns) {
  icp_server* single = start_server(1);
  const std::string peer = icp_server_endpoint(single);
  Result busy;
  const uint8_t half_second = 50;
  g_slow_started = 0;
  ASSERT_EQ(icp_call_async(peer.c_str(), "Slow", &half_second, 1, 5000, Result::cb, &busy), ICP_OK);
  // Slow holds the only worker (waiting for it, not a fixed time: busy CI machines)
  for (int i = 0; i < 1000 && g_slow_started == 0; ++i) std::this_thread::sleep_for(5ms);
  ASSERT_EQ(g_slow_started.load(), 1);
  icp_context* ctx = icp_context_create(-1);
  Result r;
  call_in(ctx, peer, "Count", r);
  std::this_thread::sleep_for(50ms);   // queued behind Slow
  icp_context_cancel(ctx);
  ASSERT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_CANCELLED);
  ASSERT_TRUE(busy.done.wait(5s));
  std::this_thread::sleep_for(200ms);
  EXPECT_EQ(g_runs.load(), 0);
  icp_context_free(ctx);
  icp_server_destroy(single);
}

TEST_F(Cancel, HandlerCancelsTheCallsItMade) {
  // A context made inside a chain is cancelled with it, and cancelling it alone leaves
  // the chain running.
  icp_context* outer = icp_context_create(-1);
  icp_context_set(outer);
  icp_context* inner = icp_context_create(-1);
  icp_context_set(nullptr);
  Result a, b;
  call_in(inner, g_peer, "Wait", a);
  ASSERT_TRUE(started_.wait());
  icp_context_cancel(inner);
  ASSERT_TRUE(a.done.wait(2s));
  EXPECT_EQ(a.status, ICP_ERR_CANCELLED);
  EXPECT_EQ(icp_context_cancelled(outer), 0);
  icp_context* again = nullptr;
  icp_context_set(outer);
  again = icp_context_create(-1);
  icp_context_set(nullptr);
  call_in(again, g_peer, "Wait", b);
  ASSERT_TRUE(started_.wait(5s, 2));
  icp_context_cancel(outer);   // the outer chain takes 'again' with it
  ASSERT_TRUE(b.done.wait(2s));
  EXPECT_EQ(b.status, ICP_ERR_CANCELLED);
  for (auto* c : {inner, again, outer}) icp_context_free(c);
}

TEST(CancelOld, ServerWithoutCancelGetsNoCancelFrame) {
  OldServer old;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(old.endpoint().c_str(), nullptr, 5000, &client), ICP_OK);
  icp_context* ctx = icp_context_create(-1);
  icp_context_set(ctx);
  Result r;
  ASSERT_EQ(icp_client_call_async(client, "Anything", nullptr, 0, 10000, Result::cb, &r), ICP_OK);
  icp_context_set(nullptr);
  std::this_thread::sleep_for(100ms);
  icp_context_cancel(ctx);
  ASSERT_TRUE(r.done.wait(2s));
  EXPECT_EQ(r.status, ICP_ERR_CANCELLED);   // ended here all the same
  std::this_thread::sleep_for(200ms);
  const auto types = old.types();
  EXPECT_EQ(std::count(types.begin(), types.end(), FrameType::Cancel), 0);
  EXPECT_EQ(std::count(types.begin(), types.end(), FrameType::Request), 1);
  icp_client_destroy(client);
  icp_context_free(ctx);
}

TEST(CancelContext, Arguments) {
  EXPECT_EQ(icp_context_cancel(nullptr), ICP_ERR_STATE);   // not handling a call
  EXPECT_EQ(icp_context_cancelled(nullptr), 0);
  EXPECT_EQ(icp_context_on_cancel(nullptr, [](int, void*) {}, nullptr), ICP_ERR_STATE);
  icp_context* ctx = icp_context_create(-1);
  EXPECT_EQ(icp_context_on_cancel(ctx, nullptr, nullptr), ICP_ERR_INVALID_ARG);
  Signal fired;
  EXPECT_EQ(icp_context_on_cancel(
                ctx, [](int c, void* s) { static_cast<Signal*>(s)->set(c ? 1 : 2); }, &fired),
            ICP_OK);
  icp_context_free(ctx);   // the last reference: the callback runs with 0
  ASSERT_TRUE(fired.wait(2s));
  EXPECT_EQ(fired.value, 2);

  icp_context* short_lived = icp_context_create(100);
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(icp_context_cancelled(short_lived), 1);   // its deadline passed
  char trace[32];
  int remaining = -5, hop = -5;
  EXPECT_EQ(icp_context_info(short_lived, trace, sizeof trace, &remaining, &hop), ICP_OK);
  EXPECT_EQ(remaining, 0);
  EXPECT_EQ(hop, 0);
  icp_context_free(short_lived);
}
