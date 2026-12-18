// Phase 3: asynchronous calls in the C interface (task 1: icp_client_call_async,
// icp_call_async) and asynchronous handlers (task 2: icp_reply_defer).

#include "icpservice.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

int echo(const uint8_t* req, size_t len, icp_reply* reply, void*) { return icp_reply_set(reply, req, len); }

// Sleeps for req[0] * 10 ms, then echoes.
int slow(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  std::this_thread::sleep_for(std::chrono::milliseconds(len ? req[0] * 10 : 0));
  return icp_reply_set(reply, req, len);
}

int failing(const uint8_t*, size_t, icp_reply* reply, void*) { return icp_reply_error(reply, "sensor 3 is offline"); }

struct TestServer {
  icp_server* h = nullptr;
  std::string endpoint;
  TestServer() {
    EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &h), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Echo", echo, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Slow", slow, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Fail", failing, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_start(h, 4), ICP_OK);
    endpoint = icp_server_endpoint(h);
  }
  ~TestServer() { icp_server_destroy(h); }
};

// Collects results of asynchronous calls.
struct Results {
  struct Entry {
    int status;
    std::vector<uint8_t> data;
    std::string error;
    std::thread::id thread;
  };
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<Entry> entries;

  static void on_result(int status, const uint8_t* data, size_t len, void* user_data) {
    auto* self = static_cast<Results*>(user_data);
    Entry e{status, std::vector<uint8_t>(data, data + len), icp_last_error(), std::this_thread::get_id()};
    std::lock_guard lock(self->mutex);
    self->entries.push_back(std::move(e));
    self->cv.notify_all();
  }

  bool wait_for(std::size_t n, std::chrono::milliseconds limit = 5s) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, limit, [&] { return entries.size() >= n; });
  }
  std::size_t count() {
    std::lock_guard lock(mutex);
    return entries.size();
  }
};

}  // namespace

TEST(Async, ManyCallsOnOneClient) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  constexpr int kCalls = 200;
  for (int i = 0; i < kCalls; ++i) {
    const uint8_t req[2] = {static_cast<uint8_t>(i), static_cast<uint8_t>(i >> 8)};
    ASSERT_EQ(icp_client_call_async(client, "Echo", req, 2, 5000, &Results::on_result, &results), ICP_OK);
  }
  ASSERT_TRUE(results.wait_for(kCalls));
  std::vector<bool> seen(kCalls);
  for (const auto& e : results.entries) {
    ASSERT_EQ(e.status, ICP_OK) << e.error;
    ASSERT_EQ(e.data.size(), 2u);
    EXPECT_TRUE(e.error.empty());
    EXPECT_NE(e.thread, std::this_thread::get_id());   // never on the calling thread
    seen[e.data[0] | (e.data[1] << 8)] = true;
  }
  EXPECT_EQ(std::count(seen.begin(), seen.end(), true), kCalls);
  icp_client_destroy(client);
}

TEST(Async, ReturnsBeforeTheReply) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  const uint8_t req = 20;   // 200 ms
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(icp_client_call_async(client, "Slow", &req, 1, 5000, &Results::on_result, &results), ICP_OK);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 100ms);
  EXPECT_EQ(results.count(), 0u);
  ASSERT_TRUE(results.wait_for(1));
  EXPECT_EQ(results.entries[0].status, ICP_OK);
  icp_client_destroy(client);
}

TEST(Async, TimeoutCompletesTheCall) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  const uint8_t req = 50;   // 500 ms
  const auto start = std::chrono::steady_clock::now();
  ASSERT_EQ(icp_client_call_async(client, "Slow", &req, 1, 50, &Results::on_result, &results), ICP_OK);
  ASSERT_TRUE(results.wait_for(1));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 400ms);
  EXPECT_EQ(results.entries[0].status, ICP_ERR_TIMEOUT);
  EXPECT_NE(results.entries[0].error.find("'Slow'"), std::string::npos) << results.entries[0].error;
  // The late reply is dropped; the client keeps working.
  std::this_thread::sleep_for(550ms);
  EXPECT_EQ(results.count(), 1u);
  uint8_t* resp = nullptr;
  size_t len = 0;
  const uint8_t one = 1;
  EXPECT_EQ(icp_client_call(client, "Echo", &one, 1, &resp, &len, 2000), ICP_OK);
  icp_buffer_free(resp);
  icp_client_destroy(client);
}

TEST(Async, RemoteErrorTextInTheCallback) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  ASSERT_EQ(icp_client_call_async(client, "Fail", nullptr, 0, 2000, &Results::on_result, &results), ICP_OK);
  ASSERT_EQ(icp_client_call_async(client, "Missing", nullptr, 0, 2000, &Results::on_result, &results), ICP_OK);
  ASSERT_TRUE(results.wait_for(2));
  for (const auto& e : results.entries) {
    EXPECT_TRUE(e.data.empty());
    if (e.status == ICP_ERR_REMOTE) EXPECT_EQ(e.error, "sensor 3 is offline");
    else EXPECT_EQ(e.status, ICP_ERR_NOT_FOUND);
  }
  icp_client_destroy(client);
}

TEST(Async, DestroyCompletesPendingCalls) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  const uint8_t req = 50;
  ASSERT_EQ(icp_client_call_async(client, "Slow", &req, 1, -1, &Results::on_result, &results), ICP_OK);
  ASSERT_EQ(icp_client_call_async(client, "Slow", &req, 1, 5000, &Results::on_result, &results), ICP_OK);
  icp_client_destroy(client);
  ASSERT_TRUE(results.wait_for(2));
  for (const auto& e : results.entries) EXPECT_EQ(e.status, ICP_ERR_DISCONNECTED);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(results.count(), 2u);   // exactly once
}

TEST(Async, ArgumentErrorsAreReturnedWithoutCallback) {
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  EXPECT_EQ(icp_client_call_async(client, "Echo", nullptr, 0, 100, nullptr, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call_async(nullptr, "Echo", nullptr, 0, 100, &Results::on_result, &results),
            ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call_async(client, "", nullptr, 0, 100, &Results::on_result, &results), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_call_async("pc-b", "Echo", nullptr, 0, 100, &Results::on_result, &results), ICP_ERR_NOT_FOUND);
  EXPECT_EQ(icp_call_async(server.endpoint.c_str(), "Echo", nullptr, 0, 100, nullptr, nullptr), ICP_ERR_INVALID_ARG);
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(results.count(), 0u);
  icp_client_destroy(client);
}

TEST(Async, OneLineCallsConnectOnFirstUse) {
  TestServer server;
  Results results;
  const uint8_t req = 7;
  // The first call connects (on a callback thread), the next ones reuse the connection.
  for (int i = 0; i < 20; ++i)
    ASSERT_EQ(icp_call_async(server.endpoint.c_str(), "Echo", &req, 1, 3000, &Results::on_result, &results), ICP_OK);
  ASSERT_TRUE(results.wait_for(20));
  for (const auto& e : results.entries) {
    EXPECT_EQ(e.status, ICP_OK) << e.error;
    EXPECT_EQ(e.data, std::vector<uint8_t>{7});
  }
}

TEST(Async, OneLineConnectFailureReachesTheCallback) {
  Results results;
  ASSERT_EQ(icp_call_async("tcp://127.0.0.1:1", "Echo", nullptr, 0, 1000, &Results::on_result, &results), ICP_OK);
  ASSERT_TRUE(results.wait_for(1));
  EXPECT_NE(results.entries[0].status, ICP_OK);
  EXPECT_FALSE(results.entries[0].error.empty());
}

namespace {
struct Nested {
  icp_client* client;
  std::atomic<int> status{-100};
  std::vector<uint8_t> data;
  std::atomic<bool> done{false};
};
}  // namespace

TEST(Async, CallbackMayMakeBlockingCalls) {
  TestServer server;
  Nested nested;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &nested.client), ICP_OK);
  const uint8_t req = 3;
  auto cb = [](int status, const uint8_t* data, size_t len, void* user_data) {
    auto* n = static_cast<Nested*>(user_data);
    if (status == ICP_OK) {
      uint8_t* resp = nullptr;
      size_t resp_len = 0;
      status = icp_client_call(n->client, "Echo", data, len, &resp, &resp_len, 2000);
      n->data.assign(resp, resp + resp_len);
      icp_buffer_free(resp);
    }
    n->status = status;
    n->done = true;
  };
  ASSERT_EQ(icp_client_call_async(nested.client, "Echo", &req, 1, 2000, cb, &nested), ICP_OK);
  for (int i = 0; i < 300 && !nested.done; ++i) std::this_thread::sleep_for(10ms);
  ASSERT_TRUE(nested.done);
  EXPECT_EQ(nested.status, ICP_OK);
  EXPECT_EQ(nested.data, std::vector<uint8_t>{3});
  icp_client_destroy(nested.client);
}

// ---- asynchronous handlers (Phase 3, task 2): icp_reply_defer ------------------------------

namespace {

// Defers the reply and finishes it on another thread after req[0] * 10 ms.
int later(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  icp_reply* deferred = nullptr;
  if (icp_reply_defer(reply, &deferred) != ICP_OK) return ICP_ERR_INTERNAL;
  std::vector<uint8_t> data(req, req + len);
  std::thread([deferred, data] {
    std::this_thread::sleep_for(std::chrono::milliseconds(data.empty() ? 0 : data[0] * 10));
    if (data.size() > 1 && data[1] == 'E') icp_reply_error(deferred, "failed later");
    else icp_reply_set(deferred, data.data(), data.size());
  }).detach();
  return ICP_OK;
}

struct DeferServer {
  icp_server* h = nullptr;
  std::string endpoint;
  explicit DeferServer(int workers) {
    EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &h), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Later", later, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_start(h, workers), ICP_OK);
    endpoint = icp_server_endpoint(h);
  }
  ~DeferServer() { icp_server_destroy(h); }
};

}  // namespace

TEST(AsyncHandler, DeferredRepliesFreeTheWorker) {
  DeferServer server(1);   // one worker: four 200 ms calls overlap only if it is free
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 2000, &client), ICP_OK);
  Results results;
  const auto start = std::chrono::steady_clock::now();
  for (uint8_t i = 0; i < 4; ++i) {
    const uint8_t req[2] = {20, i};
    ASSERT_EQ(icp_client_call_async(client, "Later", req, 2, 5000, &Results::on_result, &results), ICP_OK);
  }
  ASSERT_TRUE(results.wait_for(4));
  EXPECT_LT(std::chrono::steady_clock::now() - start, 600ms);
  for (const auto& e : results.entries) {
    EXPECT_EQ(e.status, ICP_OK) << e.error;
    EXPECT_EQ(e.data.size(), 2u);
  }
  // A deferred error reaches the caller as ICP_ERR_REMOTE.
  const uint8_t bad[2] = {1, 'E'};
  uint8_t* resp = nullptr;
  size_t len = 0;
  EXPECT_EQ(icp_client_call(client, "Later", bad, 2, &resp, &len, 2000), ICP_ERR_REMOTE);
  EXPECT_STREQ(icp_last_error(), "failed later");
  icp_client_destroy(client);
}

namespace {

struct Misuse {
  int set_after_defer = -1, defer_twice = -1, defer_null = -1, oversized = -1, error_after = -1;
};

int misuse(const uint8_t*, size_t, icp_reply* reply, void* user_data) {
  auto* m = static_cast<Misuse*>(user_data);
  m->defer_null = icp_reply_defer(reply, nullptr);
  icp_reply* deferred = nullptr;
  if (icp_reply_defer(reply, &deferred) != ICP_OK) return ICP_ERR_INTERNAL;
  const uint8_t one = 1;
  m->set_after_defer = icp_reply_set(reply, &one, 1);   // the original is taken over
  icp_reply* again = nullptr;
  m->defer_twice = icp_reply_defer(deferred, &again);
  std::vector<uint8_t> big(65u * 1024 * 1024);           // above the default limit (64 MB)
  m->oversized = icp_reply_set(deferred, big.data(), big.size());
  m->error_after = icp_reply_error(deferred, "too large");   // the handle is still valid
  return ICP_ERR_INTERNAL;                                    // ignored once deferred
}

}  // namespace

TEST(AsyncHandler, MisuseIsReported) {
  Misuse m;
  icp_server* server = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server), ICP_OK);
  ASSERT_EQ(icp_server_register(server, "Misuse", misuse, &m), ICP_OK);
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(icp_server_endpoint(server), nullptr, 2000, &client), ICP_OK);
  uint8_t* resp = nullptr;
  size_t len = 0;
  EXPECT_EQ(icp_client_call(client, "Misuse", nullptr, 0, &resp, &len, 2000), ICP_ERR_REMOTE);
  EXPECT_STREQ(icp_last_error(), "too large");
  EXPECT_EQ(m.defer_null, ICP_ERR_INVALID_ARG);
  EXPECT_EQ(m.set_after_defer, ICP_ERR_STATE);
  EXPECT_EQ(m.defer_twice, ICP_ERR_STATE);
  EXPECT_EQ(m.oversized, ICP_ERR_INVALID_ARG);
  EXPECT_EQ(m.error_after, ICP_OK);
  icp_client_destroy(client);
  icp_server_destroy(server);
}

namespace {

std::atomic<icp_reply*> g_parked{nullptr};

int park(const uint8_t*, size_t, icp_reply* reply, void*) {
  icp_reply* deferred = nullptr;
  const int rc = icp_reply_defer(reply, &deferred);
  g_parked = deferred;
  return rc;
}

}  // namespace

TEST(AsyncHandler, FinishingAfterTheServerIsGoneIsSafe) {
  icp_server* server = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server), ICP_OK);
  ASSERT_EQ(icp_server_register(server, "Park", park, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(icp_server_endpoint(server), nullptr, 2000, &client), ICP_OK);
  Results results;
  ASSERT_EQ(icp_client_call_async(client, "Park", nullptr, 0, 5000, &Results::on_result, &results), ICP_OK);
  for (int i = 0; i < 200 && !g_parked; ++i) std::this_thread::sleep_for(5ms);
  ASSERT_NE(g_parked.load(), nullptr);
  icp_server_destroy(server);   // does not wait for the parked reply
  ASSERT_TRUE(results.wait_for(1));
  EXPECT_EQ(results.entries[0].status, ICP_ERR_DISCONNECTED);
  const uint8_t one = 1;
  EXPECT_EQ(icp_reply_set(g_parked.exchange(nullptr), &one, 1), ICP_OK);   // sends nothing, frees
  icp_client_destroy(client);
}

// Call chain A -> B -> A: A's handler 'Outer' calls B, whose handler calls back 'Inner'
// on A. A has one worker. With a blocking Outer the worker would wait for B while B waits
// for A's worker; Outer defers its reply and calls B asynchronously, so the worker is
// free to serve Inner (report Section 25.4, "calling back into the caller").
namespace {

struct Chain {
  std::string a, b;
};
Chain g_chain;

int inner(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  std::vector<uint8_t> out(req, req + len);
  out.push_back('i');
  return icp_reply_set(reply, out.data(), out.size());
}

int middle(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  std::vector<uint8_t> out(req, req + len);
  out.push_back('m');
  const int rc = icp_call(g_chain.a.c_str(), "Inner", out.data(), out.size(), 3000,
                          [](int status, const uint8_t* data, size_t n, void* ud) {
                            if (status == ICP_OK) static_cast<std::vector<uint8_t>*>(ud)->assign(data, data + n);
                          },
                          &out);
  if (rc != ICP_OK) return icp_reply_error(reply, icp_last_error());
  return icp_reply_set(reply, out.data(), out.size());
}

int outer(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  icp_reply* deferred = nullptr;
  if (const int rc = icp_reply_defer(reply, &deferred); rc != ICP_OK) return rc;
  std::vector<uint8_t> out(req, req + len);
  out.push_back('o');
  const int rc = icp_call_async(
      g_chain.b.c_str(), "Middle", out.data(), out.size(), 3000,
      [](int status, const uint8_t* data, size_t n, void* ud) {
        auto* d = static_cast<icp_reply*>(ud);
        if (status == ICP_OK) icp_reply_set(d, data, n);
        else icp_reply_error(d, icp_last_error());
      },
      deferred);
  if (rc != ICP_OK) icp_reply_error(deferred, icp_last_error());
  return ICP_OK;
}

}  // namespace

TEST(AsyncHandler, CallbackIntoTheCallerWithOneWorker) {
  icp_server* a = nullptr;
  icp_server* b = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &a), ICP_OK);
  ASSERT_EQ(icp_server_register(a, "Outer", outer, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_register(a, "Inner", inner, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(a, 1), ICP_OK);
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &b), ICP_OK);
  ASSERT_EQ(icp_server_register(b, "Middle", middle, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(b, 1), ICP_OK);
  g_chain = {icp_server_endpoint(a), icp_server_endpoint(b)};

  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(g_chain.a.c_str(), nullptr, 2000, &client), ICP_OK);
  const uint8_t start = 's';
  uint8_t* resp = nullptr;
  size_t len = 0;
  ASSERT_EQ(icp_client_call(client, "Outer", &start, 1, &resp, &len, 5000), ICP_OK) << icp_last_error();
  EXPECT_EQ(std::string(reinterpret_cast<char*>(resp), len), "somi");
  icp_buffer_free(resp);
  icp_client_destroy(client);
  icp_server_destroy(b);
  icp_server_destroy(a);
}
