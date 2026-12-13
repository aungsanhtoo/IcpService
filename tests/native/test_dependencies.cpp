// Phase 0 toolchain check: Asio and msgpack from vcpkg compile, link and work together.
// Sends a msgpack array over a loopback TCP connection and checks the reply.

#include <asio.hpp>
#include <msgpack.hpp>
#include <gtest/gtest.h>

#include <thread>
#include <vector>

using asio::ip::tcp;

TEST(Dependencies, MsgpackRoundTrip) {
  msgpack::sbuffer buf;
  msgpack::pack(buf, std::vector<int>{2, 3});
  auto handle = msgpack::unpack(buf.data(), buf.size());
  EXPECT_EQ(handle.get().as<std::vector<int>>(), (std::vector<int>{2, 3}));
}

TEST(Dependencies, AsioLoopbackWithMsgpack) {
  asio::io_context io;
  tcp::acceptor acceptor(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
  const auto port = acceptor.local_endpoint().port();

  std::thread server([&] {
    tcp::socket s(io);
    acceptor.accept(s);
    char in[256];
    const size_t n = s.read_some(asio::buffer(in));
    const auto args = msgpack::unpack(in, n).get().as<std::vector<int>>();
    msgpack::sbuffer out;
    msgpack::pack(out, args.at(0) + args.at(1));
    asio::write(s, asio::buffer(out.data(), out.size()));
  });

  tcp::socket client(io);
  client.connect(tcp::endpoint(asio::ip::make_address("127.0.0.1"), port));
  msgpack::sbuffer request;
  msgpack::pack(request, std::vector<int>{2, 3});
  asio::write(client, asio::buffer(request.data(), request.size()));
  char reply[64];
  const size_t n = client.read_some(asio::buffer(reply));
  server.join();

  EXPECT_EQ(msgpack::unpack(reply, n).get().as<int>(), 5);
}
