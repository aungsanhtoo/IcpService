// Phase 3, task 6: remote objects with leases. icp_object_export, calls to "#<id>.<m>",
// release, revoke, leases across reconnects, grace periods, heartbeat timeouts, server
// stop, and leak checks.

#include "icpservice.h"
#include "protocol/frame.hpp"
#include "rpc/objects.hpp"
#include "transport/client.hpp"

#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/read.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using icp::protocol::Frame;
using icp::protocol::FrameType;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

std::atomic<int> g_freed{0};
std::atomic<bool> g_slow_done{false};
std::atomic<bool> g_saw_cancel{false};

// The exported object: a counter.
struct Counter {
  std::atomic<int> value{0};
};

void free_counter(void* object) {
  delete static_cast<Counter*>(object);
  ++g_freed;
}

int counter_method(void* object, const char* method, const uint8_t* req, size_t len, icp_reply* reply) {
  auto* c = static_cast<Counter*>(object);
  const std::string m = method;
  if (m == "Add") {
    const int now = c->value += len ? req[0] : 1;
    const uint8_t out = static_cast<uint8_t>(now);
    return icp_reply_set(reply, &out, 1);
  }
  if (m == "Slow") {
    std::this_thread::sleep_for(300ms);
    g_slow_done = true;
    return icp_reply_set(reply, nullptr, 0);
  }
  if (m == "Wait") {
    const auto until = Clock::now() + 5s;
    while (Clock::now() < until && !icp_context_cancelled(nullptr)) std::this_thread::sleep_for(5ms);
    g_saw_cancel = icp_context_cancelled(nullptr) == 1;
    return icp_reply_error(reply, "stopped");
  }
  std::string text = "no method '" + m + "'";
  return icp_reply_error(reply, text.c_str());
}

int reply_id(icp_reply* reply, uint64_t id) {
  uint8_t out[8];
  std::memcpy(out, &id, 8);
  return icp_reply_set(reply, out, 8);
}

// Exports a new counter and replies with its ID (8 bytes).
int open_counter(const uint8_t*, size_t, icp_reply* reply, void*) {
  auto* c = new Counter;
  uint64_t id = 0;
  if (const int rc = icp_object_export(reply, c, counter_method, free_counter, &id); rc != ICP_OK) {
    delete c;
    return rc;
  }
  return reply_id(reply, id);
}

// Exports, then fails: the object is freed again.
int open_and_fail(const uint8_t*, size_t, icp_reply* reply, void*) {
  uint64_t id = 0;
  icp_object_export(reply, new Counter, counter_method, free_counter, &id);
  return icp_reply_error(reply, "could not finish");
}

// Defers its reply and exports through the deferred reply on another thread.
int open_later(const uint8_t*, size_t, icp_reply* reply, void*) {
  icp_reply* later = nullptr;
  if (const int rc = icp_reply_defer(reply, &later); rc != ICP_OK) return rc;
  std::thread([later] {
    std::this_thread::sleep_for(20ms);
    uint64_t id = 0;
    if (icp_object_export(later, new Counter, counter_method, free_counter, &id) != ICP_OK) {
      icp_reply_error(later, icp_last_error());
      return;
    }
    reply_id(later, id);
  }).detach();
  return ICP_OK;
}

std::string on(uint64_t id, const char* method) {
  char buf[20];
  std::snprintf(buf, sizeof buf, "#%016llx.", static_cast<unsigned long long>(id));
  return std::string(buf) + method;
}

struct Call {
  int status = -1;
  Bytes data;
  std::string error;
};

Call call(icp_client* client, const std::string& method, Bytes req = {}, int timeout_ms = 5000) {
  uint8_t* resp = nullptr;
  size_t len = 0;
  Call c;
  c.status = icp_client_call(client, method.c_str(), req.data(), req.size(), &resp, &len, timeout_ms);
  if (c.status == ICP_OK) c.data.assign(resp, resp + len);
  else c.error = icp_last_error();
  icp_buffer_free(resp);
  return c;
}

uint64_t open(icp_client* client, const char* method = "Open") {
  const Call c = call(client, method);
  EXPECT_EQ(c.status, ICP_OK) << c.error;
  uint64_t id = 0;
  if (c.data.size() == 8) std::memcpy(&id, c.data.data(), 8);
  return id;
}

bool eventually(const std::function<bool()>& condition, std::chrono::milliseconds limit = 3s) {
  const auto until = Clock::now() + limit;
  while (Clock::now() < until) {
    if (condition()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return condition();
}

class Objects : public ::testing::Test {
 protected:
  void SetUp() override {
    g_freed = 0;
    g_slow_done = false;
    g_saw_cancel = false;
    ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server_), ICP_OK);
    ASSERT_EQ(icp_server_register(server_, "Open", open_counter, nullptr), ICP_OK);
    ASSERT_EQ(icp_server_register(server_, "OpenAndFail", open_and_fail, nullptr), ICP_OK);
    ASSERT_EQ(icp_server_register(server_, "OpenLater", open_later, nullptr), ICP_OK);
    ASSERT_EQ(icp_server_set_object_grace(server_, 0), ICP_OK);
    ASSERT_EQ(icp_server_start(server_, 4), ICP_OK);
    endpoint_ = icp_server_endpoint(server_);
    ASSERT_EQ(icp_client_connect(endpoint_.c_str(), nullptr, 5000, &client_), ICP_OK);
  }
  void TearDown() override {
    if (client_) icp_client_destroy(client_);
    if (server_) icp_server_destroy(server_);
  }
  int count() const { return icp_server_object_count(server_); }

  icp_server* server_ = nullptr;
  icp_client* client_ = nullptr;
  std::string endpoint_;
};

// A raw TCP connection that completes the handshake with the given client ID and
// heartbeat timeout, then sends what the test asks for. It never answers heartbeats.
struct RawClient {
  asio::io_context io;
  asio::ip::tcp::socket socket{io};

  RawClient(const std::string& endpoint, std::uint64_t cid, std::uint32_t hb_ms) {
    const auto port = static_cast<unsigned short>(std::stoi(endpoint.substr(endpoint.rfind(':') + 1)));
    socket.connect({asio::ip::make_address("127.0.0.1"), port});
    icp::protocol::Hello hello;
    hello.client_id = cid;
    hello.heartbeat_ms = hb_ms;
    Frame f;
    f.type = FrameType::Handshake;
    f.payload = icp::protocol::encode_hello(hello);
    send(f);
    EXPECT_EQ(read().type, FrameType::Handshake);
  }
  void send(const Frame& f) { asio::write(socket, asio::buffer(icp::protocol::encode(f))); }
  Frame read() {
    Bytes header(icp::protocol::kHeaderSize);
    asio::read(socket, asio::buffer(header));
    icp::protocol::Header h;
    EXPECT_EQ(icp::protocol::decode_header(header, h), icp::protocol::Error::None);
    Bytes body(h.body_size());
    asio::read(socket, asio::buffer(body));
    Frame f;
    EXPECT_EQ(icp::protocol::decode_body(h, body, f), icp::protocol::Error::None);
    return f;
  }
  uint64_t open(std::uint64_t request_id = 1) {
    Frame f;
    f.request_id = request_id;
    f.method = "Open";
    send(f);
    const Frame r = read();
    EXPECT_EQ(r.type, FrameType::Response);
    uint64_t id = 0;
    if (r.payload.size() == 8) std::memcpy(&id, r.payload.data(), 8);
    return id;
  }
};

}  // namespace

// ---- rules, without a server ---------------------------------------------------------

TEST(ObjectRules, CallNames) {
  const auto name = icp::rpc::object_call_name(0x00a1b2c3d4e5f607ull, "Grab");
  EXPECT_EQ(name, "#00a1b2c3d4e5f607.Grab");
  const auto parsed = icp::rpc::parse_object_call(name);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->id, 0x00a1b2c3d4e5f607ull);
  EXPECT_EQ(parsed->method, "Grab");
  EXPECT_EQ(icp::rpc::parse_object_call("#00a1b2c3d4e5f607.~")->method, "~");
  for (const char* bad : {"Grab", "#00a1b2c3d4e5f607", "#00a1b2c3d4e5f607.", "#00A1B2C3D4E5F607.Grab",
                          "#0a1b2c3d4e5f607.Grab", "#00a1b2c3d4e5f6g7.Grab"})
    EXPECT_FALSE(icp::rpc::parse_object_call(bad)) << bad;
}

TEST(ObjectRules, ClientIdInTheHandshake) {
  icp::protocol::Hello hello, read;
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(hello), read), icp::protocol::Error::None);
  EXPECT_EQ(read.client_id, 0u);
  hello.client_id = 0xfedcba9876543210ull;
  ASSERT_EQ(icp::protocol::decode_hello(icp::protocol::encode_hello(hello), read), icp::protocol::Error::None);
  EXPECT_EQ(read.client_id, 0xfedcba9876543210ull);
}

TEST(ObjectRules, Arguments) {
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  EXPECT_EQ(icp_server_register(s, "#Open", open_counter, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_revoke(s, 42), ICP_ERR_NOT_FOUND);
  EXPECT_EQ(icp_server_revoke(nullptr, 42), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_set_object_grace(s, -1), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_set_object_grace(nullptr, 0), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_object_count(s), 0);
  EXPECT_EQ(icp_server_object_count(nullptr), -1);
  uint64_t id = 0;
  EXPECT_EQ(icp_object_export(nullptr, nullptr, counter_method, nullptr, &id), ICP_ERR_INVALID_ARG);
  icp_server_destroy(s);
}

// ---- through real calls --------------------------------------------------------------

TEST_F(Objects, ExportCallRelease) {
  const uint64_t a = open(client_);
  const uint64_t b = open(client_);
  EXPECT_NE(a, 0u);
  EXPECT_NE(a, b);
  EXPECT_EQ(count(), 2);
  EXPECT_EQ(call(client_, on(a, "Add"), {5}).data, Bytes{5});
  EXPECT_EQ(call(client_, on(a, "Add"), {2}).data, Bytes{7});
  EXPECT_EQ(call(client_, on(b, "Add"), {1}).data, Bytes{1});   // each object its own state
  const Call missing = call(client_, on(a, "Nope"));
  EXPECT_EQ(missing.status, ICP_ERR_REMOTE);
  EXPECT_NE(missing.error.find("no method 'Nope'"), std::string::npos) << missing.error;

  EXPECT_EQ(icp_client_notify(client_, on(a, "~").c_str(), nullptr, 0), ICP_OK);   // release
  EXPECT_TRUE(eventually([&] { return g_freed == 1; }));
  EXPECT_EQ(count(), 1);
  const Call gone = call(client_, on(a, "Add"));
  EXPECT_EQ(gone.status, ICP_ERR_NOT_FOUND);
  EXPECT_NE(gone.error.find("no longer exists"), std::string::npos) << gone.error;
  EXPECT_EQ(call(client_, on(b, "~")).status, ICP_OK);   // a release with a reply
  EXPECT_TRUE(eventually([&] { return g_freed == 2 && count() == 0; }));
}

TEST_F(Objects, UnknownObjectsAndBadNames) {
  EXPECT_EQ(call(client_, on(0x1234, "Add")).status, ICP_ERR_NOT_FOUND);
  const Call bad = call(client_, "#xyz.Add");
  EXPECT_EQ(bad.status, ICP_ERR_NOT_FOUND);
  EXPECT_NE(bad.error.find("not a call to an object"), std::string::npos) << bad.error;
}

TEST_F(Objects, AsyncCallAndCancelOnAnObject) {
  const uint64_t id = open(client_);
  struct Result {
    std::atomic<int> status{-1};
    static void cb(int s, const uint8_t*, size_t, void* ud) { static_cast<Result*>(ud)->status = s; }
  } added, waited;
  ASSERT_EQ(icp_client_call_async(client_, on(id, "Add").c_str(), nullptr, 0, 5000, Result::cb, &added), ICP_OK);
  EXPECT_TRUE(eventually([&] { return added.status == ICP_OK; }));

  icp_context* ctx = icp_context_create(-1);
  icp_context_set(ctx);
  ASSERT_EQ(icp_client_call_async(client_, on(id, "Wait").c_str(), nullptr, 0, 10000, Result::cb, &waited), ICP_OK);
  icp_context_set(nullptr);
  std::this_thread::sleep_for(100ms);
  icp_context_cancel(ctx);
  EXPECT_TRUE(eventually([&] { return waited.status == ICP_ERR_CANCELLED; }));
  EXPECT_TRUE(eventually([&] { return g_saw_cancel.load(); }));   // the object's method heard of it
  icp_context_free(ctx);
}

TEST_F(Objects, FailedReplyFreesItsObjects) {
  EXPECT_EQ(call(client_, "OpenAndFail").status, ICP_ERR_REMOTE);
  EXPECT_TRUE(eventually([&] { return g_freed == 1; }));
  EXPECT_EQ(icp_client_notify(client_, "Open", nullptr, 0), ICP_OK);   // nobody gets the ID
  EXPECT_TRUE(eventually([&] { return g_freed == 2; }));
  EXPECT_EQ(count(), 0);
}

TEST_F(Objects, ExportThroughADeferredReply) {
  const uint64_t id = open(client_, "OpenLater");
  EXPECT_EQ(call(client_, on(id, "Add"), {3}).data, Bytes{3});
  EXPECT_EQ(count(), 1);
}

TEST_F(Objects, ClosedClientFreesItsObjects) {
  for (int i = 0; i < 3; ++i) open(client_);
  EXPECT_EQ(count(), 3);
  icp_client_destroy(client_);
  client_ = nullptr;
  EXPECT_TRUE(eventually([&] { return count() == 0 && g_freed == 3; }));
}

TEST_F(Objects, GracePeriodKeepsObjectsUntilItEnds) {
  ASSERT_EQ(icp_server_set_object_grace(server_, 400), ICP_OK);
  open(client_);
  const auto closed = Clock::now();
  icp_client_destroy(client_);
  client_ = nullptr;
  std::this_thread::sleep_for(150ms);
  EXPECT_EQ(count(), 1);   // still within the grace period
  EXPECT_TRUE(eventually([&] { return count() == 0; }));
  EXPECT_GE(Clock::now() - closed, 350ms);
  EXPECT_TRUE(eventually([&] { return g_freed == 1; }));   // on_free runs just after the count drops
}

TEST_F(Objects, ReconnectWithinTheGraceKeepsTheLease) {
  ASSERT_EQ(icp_server_set_object_grace(server_, 400), ICP_OK);
  const std::uint64_t cid = 0x1111222233334444ull;
  uint64_t id = 0;
  {
    RawClient first(endpoint_, cid, 0);
    id = first.open();
  }   // the connection closes: the grace period starts
  std::this_thread::sleep_for(100ms);
  {
    RawClient again(endpoint_, cid, 0);   // same client ID: the same client, reconnected
    Frame f;
    f.request_id = 7;
    f.method = on(id, "Add");
    f.payload = {4};
    again.send(f);
    const Frame r = again.read();
    ASSERT_EQ(r.type, FrameType::Response);
    EXPECT_EQ(r.payload, Bytes{4});
    std::this_thread::sleep_for(600ms);   // past the first grace period: still connected
    EXPECT_EQ(count(), 1);
  }
  EXPECT_TRUE(eventually([&] { return count() == 0; }));   // closed again, no reconnect
}

TEST_F(Objects, SilentClientLosesItsObjectsAfterTheHeartbeatTimeout) {
  RawClient silent(endpoint_, 0x5555666677778888ull, 300);   // promises heartbeats, sends none
  silent.open();
  EXPECT_EQ(count(), 1);
  const auto start = Clock::now();
  EXPECT_TRUE(eventually([&] { return count() == 0; }, 5s));
  EXPECT_GE(Clock::now() - start, 150ms);
}

TEST_F(Objects, ClientWithoutIdHoldsObjectsForOneConnection) {
  ASSERT_EQ(icp_server_set_object_grace(server_, 5000), ICP_OK);   // not used without a client ID
  {
    RawClient anonymous(endpoint_, 0, 0);
    anonymous.open();
    EXPECT_EQ(count(), 1);
  }
  EXPECT_TRUE(eventually([&] { return count() == 0; }, 1s));
}

TEST_F(Objects, OnlyTheLeaseHolderCanRelease) {
  const uint64_t id = open(client_);
  icp_client* other = nullptr;
  ASSERT_EQ(icp_client_connect(endpoint_.c_str(), nullptr, 5000, &other), ICP_OK);
  EXPECT_EQ(call(other, on(id, "Add"), {2}).data, Bytes{2});   // anyone may call it
  const Call refused = call(other, on(id, "~"));
  EXPECT_EQ(refused.status, ICP_ERR_STATE);
  EXPECT_NE(refused.error.find("leased to another client"), std::string::npos) << refused.error;
  EXPECT_EQ(icp_client_notify(other, on(id, "~").c_str(), nullptr, 0), ICP_OK);   // ignored
  icp_client_destroy(other);
  std::this_thread::sleep_for(100ms);
  EXPECT_EQ(count(), 1);
  EXPECT_EQ(call(client_, on(id, "Add"), {1}).data, Bytes{3});
}

TEST_F(Objects, RevokeWaitsForTheRunningCall) {
  const uint64_t id = open(client_);
  std::atomic<int> status{-1};
  std::thread caller([&] { status = call(client_, on(id, "Slow")).status; });
  std::this_thread::sleep_for(100ms);   // Slow is running
  EXPECT_EQ(icp_server_revoke(server_, id), ICP_OK);
  EXPECT_EQ(count(), 0);
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(g_freed, 0);   // not while the call runs
  caller.join();
  EXPECT_EQ(status, ICP_OK);
  EXPECT_TRUE(g_slow_done);
  EXPECT_TRUE(eventually([&] { return g_freed == 1; }));
  EXPECT_EQ(call(client_, on(id, "Add")).status, ICP_ERR_NOT_FOUND);
  EXPECT_EQ(icp_server_revoke(server_, id), ICP_ERR_NOT_FOUND);
}

TEST_F(Objects, ServerStopFreesEverything) {
  for (int i = 0; i < 5; ++i) open(client_);
  ASSERT_EQ(icp_server_stop(server_), ICP_OK);
  EXPECT_EQ(g_freed, 5);   // on the stopping thread, before stop returns
  EXPECT_EQ(count(), 0);
}

TEST_F(Objects, LeakCheckThousandObjects) {
  std::vector<uint64_t> ids;
  for (int i = 0; i < 1000; ++i) ids.push_back(open(client_));
  EXPECT_EQ(count(), 1000);
  for (int i = 0; i < 500; ++i)
    EXPECT_EQ(icp_client_notify(client_, on(ids[i], "~").c_str(), nullptr, 0), ICP_OK);
  EXPECT_TRUE(eventually([&] { return count() == 500 && g_freed == 500; }));
  icp_client_destroy(client_);   // the other half goes with the lease
  client_ = nullptr;
  EXPECT_TRUE(eventually([&] { return count() == 0 && g_freed == 1000; }));
}

TEST(ObjectsOneLine, PoolCallsShareOneLease) {
  g_freed = 0;
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  ASSERT_EQ(icp_server_register(s, "Open", open_counter, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(s, 2), ICP_OK);
  const std::string peer = icp_server_endpoint(s);
  struct Out {
    Bytes data;
    static void cb(int status, const uint8_t* d, size_t n, void* ud) {
      if (status == ICP_OK) static_cast<Out*>(ud)->data.assign(d, d + n);
    }
  } opened, added;
  ASSERT_EQ(icp_call(peer.c_str(), "Open", nullptr, 0, 5000, Out::cb, &opened), ICP_OK);
  ASSERT_EQ(opened.data.size(), 8u);
  uint64_t id = 0;
  std::memcpy(&id, opened.data.data(), 8);
  const uint8_t one = 9;
  ASSERT_EQ(icp_call(peer.c_str(), on(id, "Add").c_str(), &one, 1, 5000, Out::cb, &added), ICP_OK);
  EXPECT_EQ(added.data, Bytes{9});
  Out released;
  ASSERT_EQ(icp_call(peer.c_str(), on(id, "~").c_str(), nullptr, 0, 5000, Out::cb, &released), ICP_OK);
  EXPECT_TRUE(eventually([&] { return icp_server_object_count(s) == 0 && g_freed == 1; }));
  icp_server_destroy(s);
}
