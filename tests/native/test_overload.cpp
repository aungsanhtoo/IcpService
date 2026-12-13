// Phase 1, task 8: admission control. Requests waiting for a worker are limited; beyond
// the limit calls get ICP_ERR_BUSY and one-way calls are dropped.

#include "rpc/server.hpp"
#include "transport/client.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using icp::rpc::Method;
using icp::rpc::Server;
using icp::rpc::ServerOptions;
using icp::transport::Client;
using icp::transport::ClientOptions;
using icp::transport::parse_endpoint;
using Bytes = std::vector<std::uint8_t>;

namespace {

// A handler that blocks until 'open' is set, so requests pile up in the queue.
struct Gate {
  std::atomic<bool> open{false};
  std::atomic<int> runs{0};

  static int handler(const uint8_t*, size_t, icp_reply*, void* user_data) {
    auto* gate = static_cast<Gate*>(user_data);
    ++gate->runs;
    while (!gate->open) std::this_thread::sleep_for(1ms);
    return ICP_OK;
  }
};

std::unique_ptr<Server> gated_server(Gate& gate, std::size_t max_queued, std::size_t max_bytes) {
  ServerOptions options;
  options.max_queued = max_queued;
  options.max_queued_bytes = max_bytes;
  auto server = std::make_unique<Server>(*parse_endpoint("tcp://127.0.0.1:0"), options);
  server->add(Method{"Wait", Gate::handler, &gate, std::nullopt});
  server->start(1);   // one worker: the first request blocks it
  return server;
}

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 3s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

}  // namespace

TEST(Overload, CallsBeyondTheQueueLimitAreBusy) {
  Gate gate;
  auto server = gated_server(gate, 3, 1u << 20);
  auto client = Client::connect(*parse_endpoint(server->endpoint()), ClientOptions{}, 2s);

  // One request runs (blocking the only worker), three wait: the queue is full.
  std::vector<std::future<int>> held;
  held.push_back(std::async(std::launch::async, [&] { return client->call("Wait", {}, 5s).status; }));
  ASSERT_TRUE(eventually([&] { return gate.runs == 1; }));
  for (int i = 0; i < 3; ++i)
    held.push_back(std::async(std::launch::async, [&] { return client->call("Wait", {}, 5s).status; }));
  std::this_thread::sleep_for(100ms);   // let them reach the queue

  const auto busy = client->call("Wait", {}, 2s);
  EXPECT_EQ(busy.status, ICP_ERR_BUSY) << busy.error;
  EXPECT_NE(busy.error.find("busy"), std::string::npos) << busy.error;

  gate.open = true;
  for (auto& f : held) EXPECT_EQ(f.get(), ICP_OK);
  EXPECT_EQ(client->call("Wait", {}, 2s).status, ICP_OK);   // room again
}

TEST(Overload, OneWayCallsBeyondTheLimitAreDropped) {
  Gate gate;
  auto server = gated_server(gate, 10, 1u << 20);
  auto client = Client::connect(*parse_endpoint(server->endpoint()), ClientOptions{}, 2s);
  const Bytes none;
  for (int i = 0; i < 50; ++i) ASSERT_EQ(client->notify("Wait", none), ICP_OK);
  ASSERT_TRUE(eventually([&] { return server->dropped_notifications() == 39; }))   // 1 runs, 10 wait
      << server->dropped_notifications();
  gate.open = true;
  EXPECT_TRUE(eventually([&] { return gate.runs == 11; })) << gate.runs;
}

TEST(Overload, QueuedBytesAreLimitedToo) {
  Gate gate;
  auto server = gated_server(gate, 1000, 64 * 1024);
  auto client = Client::connect(*parse_endpoint(server->endpoint()), ClientOptions{}, 2s);
  const Bytes chunk(40 * 1024, 7);
  auto first = std::async(std::launch::async, [&] { return client->call("Wait", chunk, 5s).status; });
  ASSERT_TRUE(eventually([&] { return gate.runs == 1; }));
  auto second = std::async(std::launch::async, [&] { return client->call("Wait", chunk, 5s).status; });
  std::this_thread::sleep_for(100ms);   // 40 KB waiting
  EXPECT_EQ(client->call("Wait", chunk, 2s).status, ICP_ERR_BUSY);   // 80 KB would exceed 64 KB; count is fine
  gate.open = true;
  EXPECT_EQ(first.get(), ICP_OK);
  EXPECT_EQ(second.get(), ICP_OK);
}

TEST(Overload, DefaultLimits) {
  const ServerOptions defaults;
  EXPECT_EQ(defaults.max_queued, 10000u);
  EXPECT_EQ(defaults.max_queued_bytes, 256u * 1024 * 1024);
}
