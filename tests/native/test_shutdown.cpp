// Phase 1, task 5: icp_shutdown. A separate program because shutdown is once per
// process; ctest runs every test in its own process. Run directly, only the first
// test of a run is meaningful, the others are skipped.

#include "icpservice.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

using namespace std::chrono_literals;

namespace {

bool g_shut_down = false;   // in this process

int echo(const uint8_t* req, size_t len, icp_reply* reply, void*) { return icp_reply_set(reply, req, len); }

int shutdown_handler(const uint8_t*, size_t, icp_reply*, void*) {
  icp_shutdown();   // from inside a handler of the default server
  return ICP_OK;
}

#define SKIP_IF_SHUT_DOWN() \
  if (g_shut_down) GTEST_SKIP() << "icp_shutdown already ran in this process; run tests one per process (ctest)"

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 3s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

bool can_connect(const std::string& endpoint) {
  icp_client* c = nullptr;
  const int rc = icp_client_connect(endpoint.c_str(), nullptr, 1000, &c);
  icp_client_destroy(c);
  return rc == ICP_OK;
}

}  // namespace

TEST(Shutdown, StopsDefaultServerAndPool) {
  SKIP_IF_SHUT_DOWN();
  ASSERT_EQ(icp_serve("Echo", echo, nullptr), ICP_OK);
  ASSERT_EQ(icp_listen("tcp://127.0.0.1:0", 0), ICP_OK);
  const std::string ep = icp_listen_endpoint();
  const uint8_t byte = 1;
  ASSERT_EQ(icp_call(ep.c_str(), "Echo", &byte, 1, 2000, nullptr, nullptr), ICP_OK);

  // A level-2 server is not affected by icp_shutdown.
  icp_server* own = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &own), ICP_OK);
  ASSERT_EQ(icp_server_register(own, "Echo", echo, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(own, 0), ICP_OK);

  icp_shutdown();
  g_shut_down = true;
  icp_shutdown();   // idempotent

  EXPECT_EQ(icp_call(ep.c_str(), "Echo", &byte, 1, 2000, nullptr, nullptr), ICP_ERR_STATE);
  EXPECT_EQ(icp_serve("More", echo, nullptr), ICP_ERR_STATE);
  EXPECT_EQ(icp_listen("tcp://127.0.0.1:0", 0), ICP_ERR_STATE);
  EXPECT_STREQ(icp_listen_endpoint(), ep.c_str());   // still readable
  EXPECT_FALSE(can_connect(ep));                     // the default server is stopped

  icp_client* c = nullptr;
  ASSERT_EQ(icp_client_connect(icp_server_endpoint(own), nullptr, 2000, &c), ICP_OK);
  uint8_t* resp = nullptr;
  size_t len = 0;
  EXPECT_EQ(icp_client_call(c, "Echo", &byte, 1, &resp, &len, 2000), ICP_OK);
  icp_buffer_free(resp);
  icp_client_destroy(c);
  icp_server_destroy(own);
}

TEST(Shutdown, FromInsideAHandler) {
  SKIP_IF_SHUT_DOWN();
  ASSERT_EQ(icp_serve("Shutdown", shutdown_handler, nullptr), ICP_OK);
  ASSERT_EQ(icp_listen("tcp://127.0.0.1:0", 2), ICP_OK);
  const std::string ep = icp_listen_endpoint();

  const int rc = icp_call(ep.c_str(), "Shutdown", nullptr, 0, 3000, nullptr, nullptr);
  g_shut_down = true;
  EXPECT_TRUE(rc == ICP_OK || rc == ICP_ERR_DISCONNECTED) << rc << " " << icp_last_error();
  EXPECT_EQ(icp_call(ep.c_str(), "Shutdown", nullptr, 0, 1000, nullptr, nullptr), ICP_ERR_STATE);
  EXPECT_TRUE(eventually([&] { return !can_connect(ep); }));   // stopped by the helper thread
}

namespace {
int slow_echo(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  std::this_thread::sleep_for(500ms);
  return icp_reply_set(reply, req, len);
}
std::atomic<int> g_async_status{-100};
std::atomic<int> g_async_count{0};
void on_async(int status, const uint8_t*, size_t, void*) {
  g_async_status = status;
  ++g_async_count;
}
}  // namespace

// Phase 3: asynchronous pool calls still running complete (ICP_ERR_DISCONNECTED) before
// icp_shutdown returns; asynchronous calls after it fail with ICP_ERR_STATE.
TEST(Shutdown, CompletesAsynchronousCalls) {
  SKIP_IF_SHUT_DOWN();
  icp_server* own = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &own), ICP_OK);
  ASSERT_EQ(icp_server_register(own, "Slow", slow_echo, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(own, 0), ICP_OK);
  const std::string ep = icp_server_endpoint(own);
  const uint8_t byte = 1;
  ASSERT_EQ(icp_call(ep.c_str(), "Slow", &byte, 1, 2000, nullptr, nullptr), ICP_OK);   // connected

  ASSERT_EQ(icp_call_async(ep.c_str(), "Slow", &byte, 1, -1, on_async, nullptr), ICP_OK);
  std::this_thread::sleep_for(50ms);
  icp_shutdown();
  g_shut_down = true;
  EXPECT_EQ(g_async_count.load(), 1);
  EXPECT_EQ(g_async_status.load(), ICP_ERR_DISCONNECTED);
  EXPECT_EQ(icp_call_async(ep.c_str(), "Slow", &byte, 1, 100, on_async, nullptr), ICP_ERR_STATE);

  icp_client* c = nullptr;
  ASSERT_EQ(icp_client_connect(ep.c_str(), nullptr, 2000, &c), ICP_OK);
  EXPECT_EQ(icp_client_call_async(c, "Slow", &byte, 1, 100, on_async, nullptr), ICP_ERR_STATE);
  icp_client_destroy(c);
  icp_server_destroy(own);
}
