// Phase 1, task 5: connection pool behind icp_call.

#include "rpc/connection_pool.hpp"
#include "transport/server.hpp"

#include <asio/ip/tcp.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

using namespace icp::transport;
using icp::protocol::Frame;
using icp::protocol::FrameType;
using icp::rpc::ConnectionPool;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

// "Echo" answers; "Drop" closes the connection without answering.
struct PoolServer {
  PoolServer() : server(Server::create(*parse_endpoint("tcp://127.0.0.1:0"), {})) {
    server->start([](const std::shared_ptr<Session>& session, Frame&& frame) {
      if (frame.method == "Drop") return session->close("dropped by test");
      Frame reply;
      reply.type = FrameType::Response;
      reply.request_id = frame.request_id;
      reply.payload = std::move(frame.payload);
      session->send(reply);
    });
  }
  Endpoint endpoint() const { return server->local_endpoint(); }
  std::shared_ptr<Server> server;
};

// Accepts connections but never answers the handshake: connecting "hangs".
struct SilentServer {
  SilentServer() : acceptor(io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)) {
    accept();
    thread = std::thread([this] { io.run(); });
  }
  ~SilentServer() {
    io.stop();
    thread.join();
  }
  void accept() {
    acceptor.async_accept([this](std::error_code ec, asio::ip::tcp::socket s) {
      if (ec) return;
      held.push_back(std::move(s));
      accept();
    });
  }
  Endpoint endpoint() const {
    return *parse_endpoint("tcp://127.0.0.1:" + std::to_string(acceptor.local_endpoint().port()));
  }
  asio::io_context io;
  asio::ip::tcp::acceptor acceptor;
  std::vector<asio::ip::tcp::socket> held;
  std::thread thread;
};

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 2s) {
  const auto end = Clock::now() + limit;
  while (Clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

}  // namespace

TEST(Pool, ReusesOneConnectionPerPeer) {
  PoolServer a, b;
  ConnectionPool pool;
  for (int i = 0; i < 50; ++i) {
    const Bytes req = {static_cast<std::uint8_t>(i)};
    EXPECT_EQ(pool.call(a.endpoint(), "Echo", req, 2s).payload, req);
    EXPECT_EQ(pool.call(b.endpoint(), "Echo", req, 2s).payload, req);
  }
  EXPECT_EQ(pool.open_count(), 2u);
  EXPECT_EQ(a.server->session_count(), 1u);
  EXPECT_EQ(b.server->session_count(), 1u);
}

TEST(Pool, ConcurrentFirstCallsOpenOneConnection) {
  PoolServer s;
  ConnectionPool pool;
  std::vector<std::future<int>> calls;
  for (int i = 0; i < 16; ++i)
    calls.push_back(std::async(std::launch::async, [&] { return pool.call(s.endpoint(), "Echo", {}, 2s).status; }));
  for (auto& f : calls) EXPECT_EQ(f.get(), ICP_OK);
  EXPECT_EQ(s.server->session_count(), 1u);
}

TEST(Pool, DroppedConnectionIsNotRetriedButReplacedForTheNextCall) {
  PoolServer s;
  ConnectionPool pool;
  ASSERT_EQ(pool.call(s.endpoint(), "Echo", {}, 2s).status, ICP_OK);
  const auto dropped = pool.call(s.endpoint(), "Drop", {}, 2s);
  EXPECT_EQ(dropped.status, ICP_ERR_DISCONNECTED) << dropped.error;   // not repeated

  const Bytes req = {7};
  const auto again = pool.call(s.endpoint(), "Echo", req, 2s);
  ASSERT_EQ(again.status, ICP_OK) << again.error;
  EXPECT_EQ(again.payload, req);
  EXPECT_TRUE(eventually([&] { return s.server->session_count() == 1; }));
}

TEST(Pool, TimeoutCoversConnecting) {
  SilentServer silent;
  ConnectionPool pool;
  const auto start = Clock::now();
  const auto r = pool.call(silent.endpoint(), "Echo", {}, 300ms);
  const auto elapsed = Clock::now() - start;
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT) << r.error;
  EXPECT_GE(elapsed, 250ms);
  EXPECT_LT(elapsed, 1500ms);
}

TEST(Pool, SlowPeerDoesNotDelayOtherPeers) {
  SilentServer silent;
  PoolServer good;
  ConnectionPool pool;
  auto stuck = std::async(std::launch::async, [&] { return pool.call(silent.endpoint(), "Echo", {}, 1500ms).status; });
  std::this_thread::sleep_for(50ms);   // the slow connect is in progress
  const auto start = Clock::now();
  EXPECT_EQ(pool.call(good.endpoint(), "Echo", {}, 2s).status, ICP_OK);
  EXPECT_LT(Clock::now() - start, 500ms);
  EXPECT_EQ(stuck.get(), ICP_ERR_TIMEOUT);
}

TEST(Pool, CloseAllThenReconnect) {
  PoolServer a, b;
  ConnectionPool pool;
  ASSERT_EQ(pool.call(a.endpoint(), "Echo", {}, 2s).status, ICP_OK);
  ASSERT_EQ(pool.call(b.endpoint(), "Echo", {}, 2s).status, ICP_OK);
  EXPECT_EQ(pool.open_count(), 2u);
  pool.close_all();
  EXPECT_EQ(pool.open_count(), 0u);
  EXPECT_EQ(pool.call(a.endpoint(), "Echo", {}, 2s).status, ICP_OK);
  EXPECT_EQ(pool.open_count(), 1u);
}

TEST(Pool, UnreachablePeerReportsAnError) {
  ConnectionPool pool;
  // Port 1 on loopback: refused (Windows retries for about 2 s first).
  const auto r = pool.call(*parse_endpoint("tcp://127.0.0.1:1"), "Echo", {}, 5s);
  EXPECT_EQ(r.status, ICP_ERR_DISCONNECTED) << r.error;
  EXPECT_FALSE(r.error.empty());
}
