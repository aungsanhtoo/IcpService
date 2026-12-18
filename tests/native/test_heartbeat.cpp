// Phase 3, task 3: heartbeats (client side, server silence limit), icp_set_heartbeat, and
// client handles that connect again after their connection closed.

#include "icpservice.h"
#include "protocol/frame.hpp"
#include "transport/client.hpp"
#include "transport/endpoint.hpp"
#include "transport/server.hpp"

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

// Heartbeat timings of the tests: short to keep the tests quick, with room for a busy CI
// machine, where a thread can stall for well over 100 ms.
constexpr int kIntervalMs = 100;
constexpr int kTimeoutMs = 600;
constexpr auto kTimeout = std::chrono::milliseconds(kTimeoutMs);

// Sets the process-wide heartbeat for one test and restores the default afterwards.
struct HeartbeatScope {
  HeartbeatScope(int interval_ms, int timeout_ms) { EXPECT_EQ(icp_set_heartbeat(interval_ms, timeout_ms), ICP_OK); }
  ~HeartbeatScope() { icp_set_heartbeat(1000, 3000); }
};

// A server written with raw sockets. It completes the handshake on every connection.
// The first 'silent' connections then read and ignore everything: no replies, no
// heartbeats, like a hung process or a lost network. Later connections echo requests.
class FakeServer {
 public:
  explicit FakeServer(int silent) : silent_(silent), acceptor_(io_, {asio::ip::make_address("127.0.0.1"), 0}) {
    accept();
    thread_ = std::thread([this] { io_.run(); });
  }
  ~FakeServer() {
    io_.stop();
    thread_.join();
  }

  std::string endpoint() const { return "tcp://127.0.0.1:" + std::to_string(acceptor_.local_endpoint().port()); }
  int accepted() const { return accepted_; }
  // Value of "hb" in the last handshake.
  std::uint32_t last_heartbeat_ms() const { return last_hb_; }

 private:
  struct Conn : std::enable_shared_from_this<Conn> {
    Conn(FakeServer& s, asio::ip::tcp::socket sock, bool silent) : server(s), socket(std::move(sock)), silent(silent) {}
    FakeServer& server;
    asio::ip::tcp::socket socket;
    bool silent;
    Bytes header = Bytes(icp::protocol::kHeaderSize);
    icp::protocol::Header h;
    Bytes body;

    void read_header() {
      asio::async_read(socket, asio::buffer(header), [self = shared_from_this()](std::error_code ec, std::size_t) {
        if (ec || icp::protocol::decode_header(self->header, self->h) != icp::protocol::Error::None) return;
        self->body.resize(self->h.body_size());
        asio::async_read(self->socket, asio::buffer(self->body), [self](std::error_code ec2, std::size_t) {
          if (!ec2) self->on_body();
        });
      });
    }
    void on_body() {
      Frame f;
      if (icp::protocol::decode_body(h, body, f) != icp::protocol::Error::None) return;
      if (f.type == FrameType::Handshake) {
        icp::protocol::Hello hello;
        if (icp::protocol::decode_hello(f.payload, hello) == icp::protocol::Error::None)
          server.last_hb_ = hello.heartbeat_ms;
        Frame reply;
        reply.type = FrameType::Handshake;
        reply.payload = icp::protocol::encode_hello({});
        send(reply);
      } else if (!silent && f.type == FrameType::Request && f.request_id != 0) {   // id 0: one-way
        Frame reply;
        reply.type = FrameType::Response;
        reply.request_id = f.request_id;
        reply.payload = f.payload;
        send(reply);
      } else if (!silent && f.type == FrameType::Heartbeat) {
        Frame pong;
        pong.type = FrameType::Heartbeat;
        send(pong);
      }
      read_header();
    }
    void send(const Frame& f) {
      auto bytes = std::make_shared<Bytes>(icp::protocol::encode(f));
      asio::async_write(socket, asio::buffer(*bytes), [self = shared_from_this(), bytes](std::error_code, std::size_t) {});
    }
  };

  void accept() {
    acceptor_.async_accept([this](std::error_code ec, asio::ip::tcp::socket socket) {
      if (ec) return;
      const bool silent = accepted_++ < silent_;
      auto conn = std::make_shared<Conn>(*this, std::move(socket), silent);
      conns_.push_back(conn);   // keep open until the server goes away
      conn->read_header();
      accept();
    });
  }

  int silent_;
  asio::io_context io_;
  asio::ip::tcp::acceptor acceptor_;
  std::vector<std::shared_ptr<Conn>> conns_;
  std::atomic<int> accepted_{0};
  std::atomic<std::uint32_t> last_hb_{0};
  std::thread thread_;
};

int echo(const uint8_t* req, size_t len, icp_reply* reply, void*) { return icp_reply_set(reply, req, len); }

// Sleeps for req[0] * 10 ms, then echoes.
int slow(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  std::this_thread::sleep_for(std::chrono::milliseconds(len ? req[0] * 10 : 0));
  return icp_reply_set(reply, req, len);
}

struct TestServer {
  icp_server* h = nullptr;
  std::string endpoint;
  TestServer() {
    EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &h), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Echo", echo, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_register(h, "Slow", slow, nullptr), ICP_OK);
    EXPECT_EQ(icp_server_start(h, 2), ICP_OK);
    endpoint = icp_server_endpoint(h);
  }
  ~TestServer() { icp_server_destroy(h); }
};

icp::transport::ClientOptions with_heartbeat(int interval_ms, int timeout_ms) {
  icp::transport::ClientOptions options;
  options.heartbeat = icp::transport::Heartbeat{std::chrono::milliseconds(interval_ms),
                                                std::chrono::milliseconds(timeout_ms)};
  return options;
}

// Opens a raw TCP connection and completes the handshake, announcing 'hb_ms'.
void raw_handshake(asio::ip::tcp::socket& raw, std::uint16_t port, std::uint32_t hb_ms) {
  raw.connect({asio::ip::make_address("127.0.0.1"), port});
  icp::protocol::Hello hello;
  hello.heartbeat_ms = hb_ms;
  Frame f;
  f.type = FrameType::Handshake;
  f.payload = icp::protocol::encode_hello(hello);
  asio::write(raw, asio::buffer(icp::protocol::encode(f)));
  Bytes header(icp::protocol::kHeaderSize);
  asio::read(raw, asio::buffer(header));
  icp::protocol::Header h;
  ASSERT_EQ(icp::protocol::decode_header(header, h), icp::protocol::Error::None);
  ASSERT_EQ(h.type, FrameType::Handshake);
  Bytes body(h.body_size());
  asio::read(raw, asio::buffer(body));
}

template <typename F>
bool eventually(F condition, std::chrono::milliseconds limit = 5s) {
  const auto end = Clock::now() + limit;
  while (Clock::now() < end) {
    if (condition()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return condition();
}

}  // namespace

// ---- handshake ---------------------------------------------------------------------

TEST(Heartbeat, HelloCarriesTheTimeoutOnlyWhenSet) {
  icp::protocol::Hello plain{1, "secret", "pc-a/ui"};
  icp::protocol::Hello with_hb = plain;
  with_hb.heartbeat_ms = 3000;
  EXPECT_LT(icp::protocol::encode_hello(plain).size(), icp::protocol::encode_hello(with_hb).size());

  icp::protocol::Hello out;
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(with_hb), out), icp::protocol::Error::None);
  EXPECT_EQ(out, with_hb);
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(plain), out), icp::protocol::Error::None);
  EXPECT_EQ(out.heartbeat_ms, 0u);
}

TEST(Heartbeat, ClientAnnouncesItsTimeout) {
  FakeServer fake(0);
  auto ep = *icp::transport::parse_endpoint(fake.endpoint());
  auto client = icp::transport::Client::connect(ep, with_heartbeat(100, 400), 2s);
  EXPECT_EQ(fake.last_heartbeat_ms(), 400u);
  client->close();
  auto quiet = icp::transport::Client::connect(ep, with_heartbeat(0, 0), 2s);
  EXPECT_EQ(fake.last_heartbeat_ms(), 0u);
}

// ---- client side ---------------------------------------------------------------------

TEST(Heartbeat, SilentServerFailsWaitingCallsAtOnce) {
  FakeServer fake(1);
  auto client = icp::transport::Client::connect(*icp::transport::parse_endpoint(fake.endpoint()),
                                                with_heartbeat(kIntervalMs, kTimeoutMs), 2s);
  const auto start = Clock::now();
  const auto r = client->call("Echo", Bytes{1, 2, 3}, 10s);
  const auto took = Clock::now() - start;
  EXPECT_EQ(r.status, ICP_ERR_DISCONNECTED);
  EXPECT_NE(r.error.find("heartbeat"), std::string::npos) << r.error;
  EXPECT_GE(took, kTimeout - 50ms);
  EXPECT_LT(took, 5s);   // not the 10 s call timeout
  EXPECT_FALSE(client->is_open());
}

TEST(Heartbeat, OffWaitsForTheCallTimeout) {
  FakeServer fake(1);
  auto client = icp::transport::Client::connect(*icp::transport::parse_endpoint(fake.endpoint()),
                                                with_heartbeat(0, 0), 2s);
  const auto r = client->call("Echo", Bytes{1}, 500ms);
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT);
  EXPECT_TRUE(client->is_open());
}

TEST(Heartbeat, IdleConnectionStaysOpen) {
  TestServer server;
  auto client = icp::transport::Client::connect(*icp::transport::parse_endpoint(server.endpoint.c_str()),
                                                with_heartbeat(kIntervalMs, kTimeoutMs), 2s);
  std::this_thread::sleep_for(3 * kTimeout);   // three timeouts without calls
  EXPECT_TRUE(client->is_open());
  const auto r = client->call("Echo", Bytes{7}, 2s);
  EXPECT_EQ(r.status, ICP_OK);
}

TEST(Heartbeat, SlowHandlerKeepsTheConnection) {
  // The handler takes three heartbeat timeouts; the server's I/O thread still answers
  // heartbeats meanwhile.
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 5000, &client), ICP_OK);
  const uint8_t tenths = 3 * kTimeoutMs / 10;   // handler sleeps 3 * kTimeout (1.8 s)
  uint8_t* resp = nullptr;
  size_t resp_len = 0;
  EXPECT_EQ(icp_client_call(client, "Slow", &tenths, 1, &resp, &resp_len, 10000), ICP_OK) << icp_last_error();
  icp_buffer_free(resp);
  icp_client_destroy(client);
}

TEST(Heartbeat, AsyncCallFailsAtOnce) {
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  FakeServer fake(1);
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(fake.endpoint().c_str(), nullptr, 5000, &client), ICP_OK);

  struct Result {
    std::mutex m;
    std::condition_variable cv;
    int status = -1;
    std::string error;
  } result;
  const uint8_t req = 1;
  ASSERT_EQ(icp_client_call_async(
                client, "Echo", &req, 1, 10000,
                [](int status, const uint8_t*, size_t, void* user) {
                  auto* r = static_cast<Result*>(user);
                  std::lock_guard lock(r->m);
                  r->status = status;
                  r->error = icp_last_error();
                  r->cv.notify_all();
                },
                &result),
            ICP_OK);
  {
    std::unique_lock lock(result.m);
    ASSERT_TRUE(result.cv.wait_for(lock, 5s, [&] { return result.status != -1; }));
    EXPECT_EQ(result.status, ICP_ERR_DISCONNECTED);
    EXPECT_NE(result.error.find("heartbeat"), std::string::npos) << result.error;
  }
  icp_client_destroy(client);
}

// ---- server side ---------------------------------------------------------------------

TEST(Heartbeat, ServerClosesClientThatGoesSilent) {
  auto server = icp::transport::Server::create(*icp::transport::parse_endpoint("tcp://127.0.0.1:0"), {});
  server->start([](const std::shared_ptr<icp::transport::Session>&, Frame&&) {});
  asio::io_context io;
  asio::ip::tcp::socket raw(io);
  raw_handshake(raw, server->local_endpoint().port, kTimeoutMs);
  EXPECT_EQ(server->session_count(), 1u);

  const auto start = Clock::now();
  std::uint8_t byte = 0;
  std::error_code ec;
  asio::read(raw, asio::buffer(&byte, 1), ec);   // blocks until the server closes
  EXPECT_TRUE(ec) << "the server should close the connection";
  EXPECT_LT(Clock::now() - start, 5s);
  EXPECT_TRUE(eventually([&] { return server->session_count() == 0; }));
}

TEST(Heartbeat, ServerKeepsClientsWithoutHeartbeats) {
  // A client that announces no heartbeats (an older one, or heartbeats off) may stay
  // quiet as long as it likes.
  auto server = icp::transport::Server::create(*icp::transport::parse_endpoint("tcp://127.0.0.1:0"), {});
  server->start([](const std::shared_ptr<icp::transport::Session>&, Frame&&) {});
  asio::io_context io;
  asio::ip::tcp::socket raw(io);
  raw_handshake(raw, server->local_endpoint().port, 0);
  std::this_thread::sleep_for(600ms);
  EXPECT_EQ(server->session_count(), 1u);
}

// ---- C interface: settings and reconnect ------------------------------------------------

TEST(Heartbeat, SettingsAreChecked) {
  EXPECT_EQ(icp_set_heartbeat(-1, 3000), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_set_heartbeat(1000, -1), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_set_heartbeat(0, 3000), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_set_heartbeat(1000, 0), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_set_heartbeat(3000, 3000), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("less than"), std::string::npos);
  EXPECT_EQ(icp_set_heartbeat(0, 0), ICP_OK);
  EXPECT_EQ(icp_set_heartbeat(1000, 3000), ICP_OK);
}

TEST(Heartbeat, ClientHandleConnectsAgainAfterTheConnectionDied) {
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  FakeServer fake(1);   // first connection silent, the next one answers
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(fake.endpoint().c_str(), nullptr, 5000, &client), ICP_OK);
  const uint8_t req[] = {4, 5};
  uint8_t* resp = nullptr;
  size_t resp_len = 0;
  EXPECT_EQ(icp_client_call(client, "Echo", req, 2, &resp, &resp_len, 10000), ICP_ERR_DISCONNECTED);
  EXPECT_NE(std::string(icp_last_error()).find("heartbeat"), std::string::npos) << icp_last_error();

  // Not sent again by itself; the next call opens a new connection.
  ASSERT_EQ(icp_client_call(client, "Echo", req, 2, &resp, &resp_len, 5000), ICP_OK) << icp_last_error();
  EXPECT_EQ(resp_len, 2u);
  icp_buffer_free(resp);
  EXPECT_EQ(fake.accepted(), 2);
  EXPECT_EQ(icp_client_notify(client, "Echo", req, 2), ICP_OK);
  icp_client_destroy(client);
}

TEST(Heartbeat, AsyncCallConnectsAgainAfterTheConnectionDied) {
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  FakeServer fake(1);
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(fake.endpoint().c_str(), nullptr, 5000, &client), ICP_OK);
  const uint8_t req = 9;
  uint8_t* resp = nullptr;
  size_t resp_len = 0;
  EXPECT_EQ(icp_client_call(client, "Echo", &req, 1, &resp, &resp_len, 10000), ICP_ERR_DISCONNECTED);

  struct Result {
    std::mutex m;
    std::condition_variable cv;
    int status = -1;
  } result;
  ASSERT_EQ(icp_client_call_async(
                client, "Echo", &req, 1, 5000,
                [](int status, const uint8_t*, size_t, void* user) {
                  auto* r = static_cast<Result*>(user);
                  std::lock_guard lock(r->m);
                  r->status = status;
                  r->cv.notify_all();
                },
                &result),
            ICP_OK);
  std::unique_lock lock(result.m);
  ASSERT_TRUE(result.cv.wait_for(lock, 5s, [&] { return result.status != -1; }));
  EXPECT_EQ(result.status, ICP_OK);
  lock.unlock();
  icp_client_destroy(client);
}

TEST(Heartbeat, OneLineCallConnectsAgainAfterTheConnectionDied) {
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  FakeServer fake(1);
  const uint8_t req = 3;
  struct Out {
    int status = -1;
  } out;
  auto keep = [](int status, const uint8_t*, size_t, void* user) { static_cast<Out*>(user)->status = status; };
  EXPECT_EQ(icp_call(fake.endpoint().c_str(), "Echo", &req, 1, 10000, keep, &out), ICP_ERR_DISCONNECTED);
  EXPECT_EQ(icp_call(fake.endpoint().c_str(), "Echo", &req, 1, 5000, keep, &out), ICP_OK) << icp_last_error();
  EXPECT_EQ(out.status, ICP_OK);
}

TEST(Heartbeat, DestroyedClientHandleFailsItsPendingReconnect) {
  // Destroying the handle while an asynchronous call is still connecting completes that
  // call with ICP_ERR_DISCONNECTED or its result, exactly once.
  HeartbeatScope scope(kIntervalMs, kTimeoutMs);
  TestServer server;
  icp_client* client = nullptr;
  ASSERT_EQ(icp_client_connect(server.endpoint.c_str(), nullptr, 5000, &client), ICP_OK);
  std::atomic<int> calls{0};
  const uint8_t req = 1;
  ASSERT_EQ(icp_client_call_async(
                client, "Echo", &req, 1, 5000,
                [](int, const uint8_t*, size_t, void* user) { ++*static_cast<std::atomic<int>*>(user); }, &calls),
            ICP_OK);
  icp_client_destroy(client);
  EXPECT_TRUE(eventually([&] { return calls.load() == 1; }));
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(calls.load(), 1);
}
