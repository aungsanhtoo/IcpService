// Phase 3, task 1: asynchronous calls in the C interface (icp_client_call_async,
// icp_call_async).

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
