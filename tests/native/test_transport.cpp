// Phase 1, task 3: TCP transport (endpoint, session, server, client).

#include "transport/client.hpp"
#include "transport/endpoint.hpp"
#include "transport/server.hpp"

#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using namespace icp::transport;
using icp::protocol::Frame;
using icp::protocol::FrameType;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;

namespace {

Endpoint any_port() { return *parse_endpoint("tcp://127.0.0.1:0"); }

// Test server: "Echo" returns the request, "Fail" replies with an error, "Silent" never
// replies, one-way requests are counted.
struct EchoServer {
  explicit EchoServer(ServerOptions options = {}) : server(Server::create(any_port(), std::move(options))) {
    server->start([this](const std::shared_ptr<Session>& session, Frame&& frame) {
      if (frame.flags & icp::protocol::FrameFlags::NoReply) {
        ++notified;
        return;
      }
      if (frame.method == "Silent") return;
      Frame reply;
      reply.request_id = frame.request_id;
      if (frame.method == "Fail") {
        reply.type = FrameType::Error;
        reply.payload = icp::protocol::encode_error({ICP_ERR_REMOTE, "boom", {}});
      } else {
        reply.type = FrameType::Response;
        reply.payload = std::move(frame.payload);
      }
      session->send(reply);
    });
  }
  Endpoint endpoint() const { return server->local_endpoint(); }

  std::shared_ptr<Server> server;
  std::atomic<int> notified{0};
};

std::shared_ptr<Client> connect(const Endpoint& ep, std::string token = {}) {
  return Client::connect(ep, ClientOptions{std::move(token), "test"}, 2s);
}

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 2s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (std::chrono::steady_clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

}  // namespace

// ---- endpoints ------------------------------------------------------------------------

TEST(Endpoint, ParsesTcpAndPipe) {
  auto ep = parse_endpoint("tcp://127.0.0.1:5555");
  ASSERT_TRUE(ep);
  EXPECT_EQ(ep->host, "127.0.0.1");
  EXPECT_EQ(ep->port, 5555);
  EXPECT_EQ(ep->to_string(), "tcp://127.0.0.1:5555");

  ep = parse_endpoint("tcp://[::1]:80");
  ASSERT_TRUE(ep);
  EXPECT_EQ(ep->host, "::1");
  EXPECT_EQ(ep->to_string(), "tcp://[::1]:80");

  ep = parse_endpoint("pipe://IcpService.Main");
  ASSERT_TRUE(ep);
  EXPECT_EQ(ep->kind, Endpoint::Kind::Pipe);
  EXPECT_EQ(ep->pipe_name, "IcpService.Main");
}

TEST(Endpoint, RejectsInvalidStrings) {
  for (const char* bad : {"", "127.0.0.1:5555", "udp://h:1", "tcp://h", "tcp://:5", "tcp://h:", "tcp://h:65536",
                          "tcp://h:12x", "tcp://::1:80", "tcp://[::1]80", "pipe://", "pipe://a\\b"}) {
    std::string why;
    EXPECT_FALSE(parse_endpoint(bad, &why)) << bad;
    EXPECT_FALSE(why.empty()) << bad;
  }
}

// ---- calls ----------------------------------------------------------------------------

TEST(Transport, ServerReportsTheChosenPort) {
  EchoServer s;
  EXPECT_EQ(s.endpoint().host, "127.0.0.1");
  EXPECT_NE(s.endpoint().port, 0);
}

TEST(Transport, CallRoundTrip) {
  EchoServer s;
  auto client = connect(s.endpoint());
  const Bytes request = {0x92, 0x02, 0x03};
  const CallResult r = client->call("Echo", request, 2s);
  EXPECT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.payload, request);
  EXPECT_EQ(s.server->session_count(), 1u);
}

TEST(Transport, EmptyAndLargePayloads) {
  EchoServer s;
  auto client = connect(s.endpoint());
  EXPECT_EQ(client->call("Echo", Bytes{}, 2s).payload, Bytes{});

  Bytes big(8 * 1024 * 1024);
  for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 31);
  const CallResult r = client->call("Echo", big, 10s);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.payload, big);
}

TEST(Transport, ContextBlockReachesTheServer) {
  std::promise<icp::protocol::Context> seen;
  auto server = Server::create(any_port(), {});
  server->start([&](const std::shared_ptr<Session>& session, Frame&& frame) {
    seen.set_value(frame.context.value_or(icp::protocol::Context{}));
    Frame reply;
    reply.type = FrameType::Response;
    reply.request_id = frame.request_id;
    session->send(reply);
  });
  auto client = connect(server->local_endpoint());
  const icp::protocol::Context ctx{"trace-1", 900, 1, "pc-a/ui", std::nullopt};
  EXPECT_EQ(client->call("Inspect", Bytes{0xc0}, 2s, ctx).status, ICP_OK);
  EXPECT_EQ(seen.get_future().get(), ctx);
}

TEST(Transport, ManyThreadsShareOneClient) {
  // Replies are matched by request id, so concurrent calls must each get their own answer.
  EchoServer s;
  auto client = connect(s.endpoint());
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 300; ++i) {
        const Bytes request = {static_cast<std::uint8_t>(t), static_cast<std::uint8_t>(i), 0x55};
        const CallResult r = client->call("Echo", request, 5s);
        if (r.status != ICP_OK || r.payload != request) ++wrong;
      }
    });
  }
  for (auto& th : threads) th.join();
  EXPECT_EQ(wrong.load(), 0);
}

TEST(Transport, RemoteErrorCarriesStatusAndText) {
  EchoServer s;
  auto client = connect(s.endpoint());
  const CallResult r = client->call("Fail", Bytes{}, 2s);
  EXPECT_EQ(r.status, ICP_ERR_REMOTE);
  EXPECT_EQ(r.error, "boom");
  EXPECT_EQ(client->call("Echo", Bytes{1}, 2s).status, ICP_OK);   // connection still usable
}

TEST(Transport, CallTimesOutAndConnectionStaysUsable) {
  EchoServer s;
  auto client = connect(s.endpoint());
  const auto start = std::chrono::steady_clock::now();
  const CallResult r = client->call("Silent", Bytes{}, 150ms);
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT);
  EXPECT_GE(std::chrono::steady_clock::now() - start, 140ms);
  EXPECT_EQ(client->call("Echo", Bytes{7}, 2s).payload, Bytes{7});
}

TEST(Transport, NotifyExpectsNoReply) {
  EchoServer s;
  auto client = connect(s.endpoint());
  for (int i = 0; i < 5; ++i) EXPECT_EQ(client->notify("Log", Bytes{1}), ICP_OK);
  EXPECT_TRUE(eventually([&] { return s.notified == 5; }));
}

// ---- connection failures ---------------------------------------------------------------

TEST(Transport, WrongTokenIsRejected) {
  ServerOptions options;
  options.auth_token = "secret";
  EchoServer s(options);
  try {
    connect(s.endpoint(), "wrong");
    FAIL() << "connect should fail";
  } catch (const TransportError& e) {
    EXPECT_EQ(e.status(), ICP_ERR_AUTH);
  }
  EXPECT_EQ(connect(s.endpoint(), "secret")->call("Echo", Bytes{1}, 2s).status, ICP_OK);
}

TEST(Transport, ConnectionRefused) {
  Endpoint ep;
  {
    EchoServer s;
    ep = s.endpoint();
  }   // server gone: nothing listens on that port any more
  try {
    // Windows retries the connection for about 2 s before reporting it refused.
    Client::connect(ep, {}, 10s);
    FAIL() << "connect should fail";
  } catch (const TransportError& e) {
    EXPECT_EQ(e.status(), ICP_ERR_DISCONNECTED);
  }
}

TEST(Transport, HandshakeTimeoutOnTheClient) {
  // A listener that accepts but never answers the handshake.
  asio::io_context io;
  asio::ip::tcp::acceptor mute(io, {asio::ip::make_address("127.0.0.1"), 0});
  Endpoint ep = any_port();
  ep.port = mute.local_endpoint().port();
  try {
    Client::connect(ep, {}, 200ms);
    FAIL() << "connect should time out";
  } catch (const TransportError& e) {
    EXPECT_EQ(e.status(), ICP_ERR_TIMEOUT);
  }
}

TEST(Transport, ServerStopDisconnectsWaitingCalls) {
  EchoServer s;
  auto client = connect(s.endpoint());
  std::thread stopper([&] {
    std::this_thread::sleep_for(100ms);
    s.server->stop();
  });
  const CallResult r = client->call("Silent", Bytes{}, 5s);
  stopper.join();
  EXPECT_EQ(r.status, ICP_ERR_DISCONNECTED);
  EXPECT_FALSE(client->is_open());
  EXPECT_EQ(client->call("Echo", Bytes{}, 1s).status, ICP_ERR_DISCONNECTED);
}

TEST(Transport, ClosedClientFailsCalls) {
  EchoServer s;
  auto client = connect(s.endpoint());
  client->close();
  EXPECT_EQ(client->call("Echo", Bytes{}, 1s).status, ICP_ERR_DISCONNECTED);
  EXPECT_TRUE(eventually([&] { return s.server->session_count() == 0; }));
}

// ---- hostile or broken peers -------------------------------------------------------------

TEST(Transport, ServerClosesSilentConnectionsAfterHandshakeTimeout) {
  ServerOptions options;
  options.handshake_timeout = 150ms;
  EchoServer s(options);
  asio::io_context io;
  asio::ip::tcp::socket raw(io);
  raw.connect({asio::ip::make_address("127.0.0.1"), s.endpoint().port});
  char byte;
  std::error_code ec;
  asio::read(raw, asio::buffer(&byte, 1), ec);   // blocks until the server closes
  EXPECT_EQ(ec, asio::error::eof);
}

TEST(Transport, ServerDropsGarbageAndKeepsServing) {
  EchoServer s;
  {
    asio::io_context io;
    asio::ip::tcp::socket raw(io);
    raw.connect({asio::ip::make_address("127.0.0.1"), s.endpoint().port});
    const std::string http = "GET / HTTP/1.1\r\nHost: x\r\n\r\n";
    asio::write(raw, asio::buffer(http));
    char byte;
    std::error_code ec;
    asio::read(raw, asio::buffer(&byte, 1), ec);
    EXPECT_TRUE(ec);   // closed by the server
  }
  EXPECT_EQ(connect(s.endpoint())->call("Echo", Bytes{9}, 2s).payload, Bytes{9});
}

TEST(Transport, RequestBeforeHandshakeIsRejected) {
  EchoServer s;
  asio::io_context io;
  asio::ip::tcp::socket raw(io);
  raw.connect({asio::ip::make_address("127.0.0.1"), s.endpoint().port});
  Frame f;
  f.request_id = 1;
  f.method = "Echo";
  asio::write(raw, asio::buffer(icp::protocol::encode(f)));

  Bytes header(icp::protocol::kHeaderSize);
  asio::read(raw, asio::buffer(header));
  icp::protocol::Header h;
  ASSERT_EQ(icp::protocol::decode_header(header, h), icp::protocol::Error::None);
  EXPECT_EQ(h.type, FrameType::Error);   // explained, then closed
}

// ---- rough latency (printed, not asserted) ---------------------------------------------------

TEST(Transport, LoopbackLatency) {
  EchoServer s;
  auto client = connect(s.endpoint());
  const Bytes request(64, 0x11);
  for (int i = 0; i < 200; ++i) client->call("Echo", request, 2s);   // warm up
  std::vector<double> us;
  for (int i = 0; i < 2000; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    client->call("Echo", request, 2s);
    us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(us.begin(), us.end());
  std::printf("[ latency  ] 64 B echo over TCP loopback: p50 %.0f us, p99 %.0f us\n", us[1000], us[1980]);
}
