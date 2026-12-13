// Phase 1, task 5: one-line calls (icp_call, icp_serve, icp_serve_typed, icp_listen)
// through the DLL. The default server exists once per process: every test uses the
// one started by default_endpoint(). icp_shutdown is tested in test_shutdown.cpp,
// a separate program.

#include "icpservice.h"

#include <gtest/gtest.h>
#include <msgpack.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

int echo(const uint8_t* req, size_t len, icp_reply* reply, void*) { return icp_reply_set(reply, req, len); }

// Collects what icp_call delivers to its callback.
struct Outcome {
  int status = -1;
  Bytes data;
  bool data_was_null = false;
  std::string error;   // icp_last_error() inside the callback
  int calls = 0;
};

void collect(int status, const uint8_t* data, size_t len, void* user_data) {
  auto* o = static_cast<Outcome*>(user_data);
  ++o->calls;
  o->status = status;
  o->data_was_null = data == nullptr;
  if (data) o->data.assign(data, data + len);
  o->error = icp_last_error();
}

Outcome call(const std::string& peer, const char* method, const Bytes& req = {}, int timeout_ms = 5000) {
  Outcome o;
  const int rc = icp_call(peer.c_str(), method, req.data(), req.size(), timeout_ms, collect, &o);
  EXPECT_EQ(rc, o.status);
  EXPECT_EQ(o.calls, 1);
  return o;
}

// "Nested" calls another method of the same default server from inside a handler.
int nested(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  Outcome inner;
  const char* self = icp_listen_endpoint();
  if (icp_call(self, "D.Echo", req, len, 2000, collect, &inner) != ICP_OK)
    return icp_reply_error(reply, ("inner call failed: " + inner.error).c_str());
  return icp_reply_set(reply, inner.data.data(), inner.data.size());
}

const icp_param_desc kAddParams[] = {
    {"a", ICP_T_I32, nullptr, ICP_T_VOID, ICP_DIR_IN, ICP_PASS_VALUE, 0},
    {"b", ICP_T_I32, nullptr, ICP_T_VOID, ICP_DIR_IN, ICP_PASS_VALUE, 0},
};

icp_method_desc add_desc() {
  icp_method_desc d{};
  d.struct_size = sizeof d;
  d.method = "D.Add";
  d.version = 1;
  d.params = kAddParams;
  d.param_count = 2;
  d.result = {"", ICP_T_I32, nullptr, ICP_T_VOID, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
  return d;
}

int add(const uint8_t* req, size_t len, icp_reply* reply, void*) {
  const auto h = msgpack::unpack(reinterpret_cast<const char*>(req), len);
  const auto args = h.get().as<std::map<std::string, msgpack::object>>().at("a").as<std::vector<int>>();
  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("r"));
  pk.pack(args.at(0) + args.at(1));
  pk.pack(std::string("o"));
  pk.pack_array(0);
  return icp_reply_set(reply, reinterpret_cast<const uint8_t*>(b.data()), b.size());
}

// Registers methods, then listens: covers icp_serve before icp_listen.
const std::string& default_endpoint() {
  static const std::string endpoint = [] {
    EXPECT_EQ(icp_listen_endpoint(), nullptr);
    EXPECT_EQ(icp_serve("D.Echo", echo, nullptr), ICP_OK) << icp_last_error();
    EXPECT_EQ(icp_serve("D.Nested", nested, nullptr), ICP_OK) << icp_last_error();
    const auto desc = add_desc();
    EXPECT_EQ(icp_serve_typed(&desc, add, nullptr), ICP_OK) << icp_last_error();
    EXPECT_EQ(icp_serve("D.Echo", echo, nullptr), ICP_ERR_INVALID_ARG);   // twice, before listen
    EXPECT_EQ(icp_listen("tcp://127.0.0.1:0", 4), ICP_OK) << icp_last_error();
    const char* ep = icp_listen_endpoint();
    return std::string(ep ? ep : "");
  }();
  return endpoint;
}

}  // namespace

TEST(OneLine, CallDefaultServer) {
  const Bytes req = {1, 2, 3};
  const auto o = call(default_endpoint(), "D.Echo", req);
  ASSERT_EQ(o.status, ICP_OK) << o.error;
  EXPECT_EQ(o.data, req);
  EXPECT_EQ(o.error, "");

  const auto empty = call(default_endpoint(), "D.Echo");
  EXPECT_EQ(empty.status, ICP_OK);
  EXPECT_TRUE(empty.data.empty());
}

TEST(OneLine, ErrorsReachTheCallbackWithText) {
  const auto o = call(default_endpoint(), "D.Missing");
  EXPECT_EQ(o.status, ICP_ERR_NOT_FOUND);
  EXPECT_TRUE(o.data_was_null);
  EXPECT_NE(o.error.find("D.Missing"), std::string::npos) << o.error;
}

TEST(OneLine, PeerChecks) {
  auto o = call("pc-b", "D.Echo");   // peer names need icp_configure (Phase 5)
  EXPECT_EQ(o.status, ICP_ERR_NOT_FOUND);
  EXPECT_NE(o.error.find("icp_configure"), std::string::npos) << o.error;

  o = call("tcp://127.0.0.1", "D.Echo");   // no port
  EXPECT_EQ(o.status, ICP_ERR_INVALID_ARG);

  Outcome n;
  EXPECT_EQ(icp_call(nullptr, "D.Echo", nullptr, 0, 100, collect, &n), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(n.status, ICP_ERR_INVALID_ARG);   // the callback runs for every outcome
  EXPECT_EQ(icp_call(default_endpoint().c_str(), nullptr, nullptr, 0, 100, collect, &n), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_call(default_endpoint().c_str(), "D.Echo", nullptr, 1, 100, collect, &n), ICP_ERR_INVALID_ARG);
}

TEST(OneLine, CallbackIsOptional) {
  const uint8_t byte = 4;
  EXPECT_EQ(icp_call(default_endpoint().c_str(), "D.Echo", &byte, 1, 2000, nullptr, nullptr), ICP_OK);
  EXPECT_EQ(icp_call(default_endpoint().c_str(), "D.Missing", &byte, 1, 2000, nullptr, nullptr), ICP_ERR_NOT_FOUND);
}

TEST(OneLine, ListenOnlyOnce) {
  default_endpoint();
  EXPECT_EQ(icp_listen("tcp://127.0.0.1:0", 0), ICP_ERR_STATE);
  EXPECT_NE(std::string(icp_last_error()).find(default_endpoint()), std::string::npos) << icp_last_error();
}

TEST(OneLine, ServeAfterListenIsServedAtOnce) {
  default_endpoint();
  static int run = 0;   // a new name per run, so --gtest_repeat works
  const std::string name = "D.Late" + std::to_string(++run);
  ASSERT_EQ(icp_serve(name.c_str(), echo, nullptr), ICP_OK) << icp_last_error();
  EXPECT_EQ(icp_serve(name.c_str(), echo, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_serve("D.Null", nullptr, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_serve(nullptr, echo, nullptr), ICP_ERR_INVALID_ARG);
  const Bytes req = {9, 9};
  EXPECT_EQ(call(default_endpoint(), name.c_str(), req).data, req);
}

TEST(OneLine, TypedOnDefaultServer) {
  const auto desc = add_desc();
  std::uint64_t sig = 0;
  ASSERT_EQ(icp_method_signature(&desc, &sig), ICP_OK);
  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("sig"));
  pk.pack(sig);
  pk.pack(std::string("a"));
  pk.pack(std::vector<int>{2, 3});
  const auto o = call(default_endpoint(), "D.Add", Bytes(b.data(), b.data() + b.size()));
  ASSERT_EQ(o.status, ICP_OK) << o.error;
  const auto h = msgpack::unpack(reinterpret_cast<const char*>(o.data.data()), o.data.size());
  const auto reply = h.get().as<std::map<std::string, msgpack::object>>();
  EXPECT_EQ(reply.at("r").as<int>(), 5);

  const Bytes wrong_sig = {0x82, 0xa3, 's', 'i', 'g', 0x01, 0xa1, 'a', 0x90};   // sig 1, no args
  EXPECT_EQ(call(default_endpoint(), "D.Add", wrong_sig).status, ICP_ERR_PROTOCOL);
}

TEST(OneLine, NestedCallFromHandler) {
  const Bytes req = {42};
  const auto o = call(default_endpoint(), "D.Nested", req);
  ASSERT_EQ(o.status, ICP_OK) << o.error;
  EXPECT_EQ(o.data, req);
}

TEST(OneLine, CallsALevel2Server) {
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  ASSERT_EQ(icp_server_register(s, "Echo", echo, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(s, 0), ICP_OK);
  const std::string ep = icp_server_endpoint(s);
  const Bytes req = {5};
  EXPECT_EQ(call(ep, "Echo", req).data, req);

  // The pooled connection dies with the server; the call is not repeated.
  icp_server_destroy(s);
  const auto o = call(ep, "Echo", req, 5000);
  EXPECT_NE(o.status, ICP_OK);
}

TEST(OneLine, ManyThreads) {
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 200; ++i) {
        const Bytes req = {static_cast<std::uint8_t>(t), static_cast<std::uint8_t>(i)};
        const auto o = call(default_endpoint(), "D.Echo", req);
        if (o.status != ICP_OK || o.data != req) ++failures;
      }
    });
  }
  for (auto& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
}

TEST(OneLine, ConfigureStillReserved) { EXPECT_EQ(icp_configure("peers.yaml"), ICP_ERR_STATE); }

TEST(OneLine, CallLatency) {
  const Bytes req(64, 0x5a);
  for (int i = 0; i < 500; ++i) call(default_endpoint(), "D.Echo", req);
  std::vector<double> us;
  for (int i = 0; i < 3000; ++i) {
    const auto t0 = Clock::now();
    Outcome o;
    icp_call(default_endpoint().c_str(), "D.Echo", req.data(), req.size(), 5000, collect, &o);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    ASSERT_EQ(o.status, ICP_OK);
  }
  std::sort(us.begin(), us.end());
  std::printf("[ latency  ] icp_call 64-byte echo (pool + dispatch): p50 %.0f us, p99 %.0f us\n",
              us[us.size() / 2], us[us.size() * 99 / 100]);
}
