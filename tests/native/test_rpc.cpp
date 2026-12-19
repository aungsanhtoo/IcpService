// Phase 1, task 4: registry, dispatch and the server/client C API (through the DLL).

#include "icpservice.h"

#include <gtest/gtest.h>
#include <msgpack.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <future>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

// A C handler that forwards to a std::function given as user_data.
using Fn = std::function<int(std::span<const std::uint8_t>, icp_reply*)>;

int trampoline(const uint8_t* req, size_t len, icp_reply* reply, void* user_data) {
  return (*static_cast<Fn*>(user_data))({req, len}, reply);
}

int reply_bytes(icp_reply* reply, std::span<const std::uint8_t> data) {
  return icp_reply_set(reply, data.data(), data.size());
}

struct TestServer {
  explicit TestServer(const char* token = nullptr) {
    EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", token, &server), ICP_OK) << icp_last_error();
  }
  ~TestServer() { icp_server_destroy(server); }

  int on(const char* method, Fn fn) {
    handlers.push_back(std::move(fn));
    return icp_server_register(server, method, trampoline, &handlers.back());
  }
  int on_typed(const icp_method_desc& desc, Fn fn) {
    handlers.push_back(std::move(fn));
    return icp_server_register_typed(server, &desc, trampoline, &handlers.back());
  }
  void start(int workers = 0) { ASSERT_EQ(icp_server_start(server, workers), ICP_OK) << icp_last_error(); }
  std::string endpoint() const {
    const char* ep = icp_server_endpoint(server);
    return ep ? ep : "";
  }

  icp_server* server = nullptr;
  std::deque<Fn> handlers;   // deque: addresses stay valid
};

struct Result {
  int status = ICP_OK;
  Bytes data;
  std::string error;
};

struct TestClient {
  explicit TestClient(const std::string& endpoint, const char* token = nullptr) {
    status = icp_client_connect(endpoint.c_str(), token, 2000, &client);
    if (status != ICP_OK) error = icp_last_error();
  }
  ~TestClient() { icp_client_destroy(client); }

  Result call(const char* method, const Bytes& req = {}, int timeout_ms = 5000) {
    uint8_t* resp = reinterpret_cast<uint8_t*>(1);
    size_t len = 99;
    Result r;
    r.status = icp_client_call(client, method, req.data(), req.size(), &resp, &len, timeout_ms);
    if (r.status == ICP_OK) {
      if (len) r.data.assign(resp, resp + len);
      else EXPECT_EQ(resp, nullptr);
      icp_buffer_free(resp);
    } else {
      EXPECT_EQ(resp, nullptr);
      EXPECT_EQ(len, 0u);
      r.error = icp_last_error();
    }
    return r;
  }

  icp_client* client = nullptr;
  int status = ICP_OK;
  std::string error;
};

int echo(std::span<const std::uint8_t> req, icp_reply* reply) { return reply_bytes(reply, req); }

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

// ---- basic calls ----------------------------------------------------------------

TEST(Rpc, EchoRoundTrip) {
  TestServer s;
  ASSERT_EQ(s.on("Echo", echo), ICP_OK);
  EXPECT_EQ(icp_server_endpoint(s.server), nullptr);   // not started yet
  s.start();
  EXPECT_EQ(s.endpoint().rfind("tcp://127.0.0.1:", 0), 0u) << s.endpoint();

  TestClient c(s.endpoint());
  ASSERT_EQ(c.status, ICP_OK) << c.error;
  const Bytes req = {1, 2, 3, 0, 255};
  const auto r = c.call("Echo", req);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.data, req);

  const auto empty = c.call("Echo");
  EXPECT_EQ(empty.status, ICP_OK);
  EXPECT_TRUE(empty.data.empty());
}

TEST(Rpc, LargePayload) {
  TestServer s;
  s.on("Echo", echo);
  s.start();
  TestClient c(s.endpoint());
  Bytes big(8 * 1024 * 1024);
  for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 7);
  const auto r = c.call("Echo", big, 10000);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.data, big);
}

TEST(Rpc, UnknownMethodIsNotFound) {
  TestServer s;
  s.on("Echo", echo);
  s.start();
  TestClient c(s.endpoint());
  const auto r = c.call("Nope");
  EXPECT_EQ(r.status, ICP_ERR_NOT_FOUND);
  EXPECT_NE(r.error.find("Nope"), std::string::npos) << r.error;
}

TEST(Rpc, HandlerErrorsReachTheCaller) {
  TestServer s;
  s.on("Fail", [](auto, icp_reply* reply) {
    icp_reply_error(reply, "sensor 3 is offline");
    return ICP_OK;
  });
  s.on("BadStatus", [](auto, icp_reply*) { return 17; });
  s.on("Void", [](auto, icp_reply*) { return ICP_OK; });
  s.on("ReplyThenFail", [](auto, icp_reply* reply) {
    const Bytes data = {9};
    reply_bytes(reply, data);
    return 3;   // the reply that was set wins
  });
  s.start();
  TestClient c(s.endpoint());

  auto r = c.call("Fail");
  EXPECT_EQ(r.status, ICP_ERR_REMOTE);
  EXPECT_EQ(r.error, "sensor 3 is offline");

  r = c.call("BadStatus");
  EXPECT_EQ(r.status, ICP_ERR_REMOTE);
  EXPECT_NE(r.error.find("17"), std::string::npos) << r.error;

  r = c.call("Void");
  EXPECT_EQ(r.status, ICP_OK);
  EXPECT_TRUE(r.data.empty());

  r = c.call("ReplyThenFail");
  EXPECT_EQ(r.status, ICP_OK);
  EXPECT_EQ(r.data, Bytes{9});
}

TEST(Rpc, ReplyCanBeSetOnlyOnce) {
  TestServer s;
  std::vector<int> codes;
  s.on("Twice", [&](auto, icp_reply* reply) {
    const Bytes data = {1};
    codes.push_back(reply_bytes(reply, data));
    codes.push_back(reply_bytes(reply, data));
    codes.push_back(icp_reply_error(reply, "late"));
    codes.push_back(icp_reply_set(nullptr, nullptr, 0));
    codes.push_back(icp_reply_set(reply, nullptr, 5));
    return ICP_OK;
  });
  s.start();
  TestClient c(s.endpoint());
  EXPECT_EQ(c.call("Twice").status, ICP_OK);
  EXPECT_EQ(codes, (std::vector<int>{ICP_OK, ICP_ERR_STATE, ICP_ERR_STATE, ICP_ERR_INVALID_ARG, ICP_ERR_INVALID_ARG}));
}

TEST(Rpc, NotifyRunsTheHandlerWithoutReply) {
  TestServer s;
  std::atomic<int> count{0};
  s.on("Tick", [&](auto req, icp_reply* reply) {
    count += static_cast<int>(req.size());
    return reply_bytes(reply, req);   // ignored: nobody waits
  });
  s.start();
  TestClient c(s.endpoint());
  const Bytes one = {1};
  for (int i = 0; i < 50; ++i) ASSERT_EQ(icp_client_notify(c.client, "Tick", one.data(), one.size()), ICP_OK);
  EXPECT_EQ(icp_client_notify(c.client, "Unknown", one.data(), one.size()), ICP_OK);   // silently dropped
  EXPECT_TRUE(eventually([&] { return count == 50; }));
  EXPECT_EQ(c.call("Tick", one).status, ICP_OK);   // connection still fine
}

TEST(Rpc, WrongTokenIsRejected) {
  TestServer s("secret");
  s.on("Echo", echo);
  s.start();
  TestClient bad(s.endpoint(), "guess");
  EXPECT_EQ(bad.status, ICP_ERR_AUTH);
  EXPECT_EQ(bad.client, nullptr);
  TestClient none(s.endpoint());
  EXPECT_EQ(none.status, ICP_ERR_AUTH);
  TestClient good(s.endpoint(), "secret");
  ASSERT_EQ(good.status, ICP_OK) << good.error;
  EXPECT_EQ(good.call("Echo").status, ICP_OK);
}

TEST(Rpc, ArgumentChecks) {
  icp_server* server = reinterpret_cast<icp_server*>(1);
  EXPECT_EQ(icp_server_create(nullptr, nullptr, &server), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(server, nullptr);
  EXPECT_EQ(icp_server_create("http://x:1", nullptr, &server), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()), "");
  EXPECT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_register(nullptr, "M", trampoline, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_start(nullptr, 0), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_stop(nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_endpoint(nullptr), nullptr);

  TestServer s;
  EXPECT_EQ(icp_server_register(s.server, "M", nullptr, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_register(s.server, "", trampoline, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_register(s.server, nullptr, trampoline, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_register(s.server, std::string(2000, 'm').c_str(), trampoline, nullptr), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_start(s.server, -1), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_start(s.server, 1000), ICP_ERR_INVALID_ARG);
  s.on("Echo", echo);
  s.start();

  uint8_t* resp = nullptr;
  size_t len = 0;
  const uint8_t byte = 1;
  EXPECT_EQ(icp_client_call(nullptr, "Echo", &byte, 1, &resp, &len, 100), ICP_ERR_INVALID_ARG);
  TestClient c(s.endpoint());
  EXPECT_EQ(icp_client_call(c.client, nullptr, &byte, 1, &resp, &len, 100), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call(c.client, "", &byte, 1, &resp, &len, 100), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call(c.client, "Echo", nullptr, 1, &resp, &len, 100), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call(c.client, "Echo", &byte, 1, nullptr, &len, 100), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_call(c.client, std::string(2000, 'm').c_str(), &byte, 1, &resp, &len, 100),
            ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_notify(nullptr, "Echo", &byte, 1), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_notify(c.client, "Echo", nullptr, 1), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_client_connect("tcp://127.0.0.1", nullptr, 100, nullptr), ICP_ERR_INVALID_ARG);
}

// ---- server life cycle ------------------------------------------------------------

TEST(Rpc, RegistrationRulesAndStates) {
  TestServer s;
  ASSERT_EQ(s.on("Echo", echo), ICP_OK);
  EXPECT_EQ(s.on("Echo", echo), ICP_ERR_INVALID_ARG);   // twice
  s.start();
  EXPECT_EQ(s.on("Late", echo), ICP_ERR_STATE);
  EXPECT_EQ(icp_server_start(s.server, 0), ICP_ERR_STATE);
  EXPECT_EQ(icp_server_stop(s.server), ICP_OK);
  EXPECT_EQ(icp_server_stop(s.server), ICP_OK);         // idempotent
  EXPECT_EQ(icp_server_start(s.server, 0), ICP_ERR_STATE);
  EXPECT_EQ(s.on("AfterStop", echo), ICP_ERR_STATE);
  EXPECT_NE(icp_server_endpoint(s.server), nullptr);     // stays valid
}

TEST(Rpc, StopBeforeStartAndDestroyWithoutStop) {
  TestServer a;
  EXPECT_EQ(icp_server_stop(a.server), ICP_OK);
  EXPECT_EQ(icp_server_start(a.server, 0), ICP_ERR_STATE);

  icp_server* b = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &b), ICP_OK);
  ASSERT_EQ(icp_server_register(b, "Echo", trampoline, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_start(b, 1), ICP_OK);
  icp_server_destroy(b);   // stops on the way
}

TEST(Rpc, FailedStartCanBeRetried) {
  TestServer first;
  first.on("Echo", echo);
  first.start();

  // Same port: the bind fails while the first server holds it.
  icp_server* second = nullptr;
  ASSERT_EQ(icp_server_create(first.endpoint().c_str(), nullptr, &second), ICP_OK);
  EXPECT_EQ(icp_server_start(second, 0), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("cannot listen"), std::string::npos) << icp_last_error();
  ASSERT_EQ(icp_server_stop(first.server), ICP_OK);
  EXPECT_EQ(icp_server_start(second, 0), ICP_OK) << icp_last_error();
  icp_server_destroy(second);
}

#ifdef _WIN32
TEST(Rpc, NamedPipeThroughTheCApi) {
  const std::string endpoint = "pipe://IcpService.RpcTest." + std::to_string(std::random_device{}());
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create(endpoint.c_str(), "secret", &s), ICP_OK);
  Fn handler = echo;
  ASSERT_EQ(icp_server_register(s, "Echo", trampoline, &handler), ICP_OK);
  ASSERT_EQ(icp_server_start(s, 0), ICP_OK) << icp_last_error();
  EXPECT_EQ(std::string(icp_server_endpoint(s)), endpoint);

  TestClient c(endpoint, "secret");
  ASSERT_EQ(c.status, ICP_OK) << c.error;
  const Bytes req = {1, 2, 3};
  EXPECT_EQ(c.call("Echo", req).data, req);

  TestClient wrong(endpoint, "guess");
  EXPECT_EQ(wrong.status, ICP_ERR_AUTH) << wrong.error;

  // One-line call over the pipe, through the connection pool.
  // (The pool connects without a token before Phase 5, so this server has none.)
  icp_server* open_server = nullptr;
  const std::string open_endpoint = endpoint + ".Open";
  ASSERT_EQ(icp_server_create(open_endpoint.c_str(), nullptr, &open_server), ICP_OK);
  ASSERT_EQ(icp_server_register(open_server, "Echo", trampoline, &handler), ICP_OK);
  ASSERT_EQ(icp_server_start(open_server, 0), ICP_OK) << icp_last_error();
  Bytes got;
  const int rc = icp_call(open_endpoint.c_str(), "Echo", req.data(), req.size(), 2000,
                          [](int, const uint8_t* data, size_t len, void* ud) {
                            if (data) static_cast<Bytes*>(ud)->assign(data, data + len);
                          },
                          &got);
  EXPECT_EQ(rc, ICP_OK) << icp_last_error();
  EXPECT_EQ(got, req);

  icp_server_destroy(open_server);
  icp_server_destroy(s);
  icp_client* none = nullptr;
  EXPECT_EQ(icp_client_connect(endpoint.c_str(), nullptr, 500, &none), ICP_ERR_DISCONNECTED);
}
#endif

TEST(Rpc, StopWaitsForRunningHandlers) {
  TestServer s;
  std::atomic<bool> entered{false};
  std::atomic<bool> finished{false};
  s.on("Slow", [&](auto, icp_reply*) {
    entered = true;
    std::this_thread::sleep_for(300ms);
    finished = true;
    return ICP_OK;
  });
  s.start();
  TestClient c(s.endpoint());
  auto call = std::async(std::launch::async, [&] { return c.call("Slow").status; });
  ASSERT_TRUE(eventually([&] { return entered.load(); }));
  ASSERT_EQ(icp_server_stop(s.server), ICP_OK);
  EXPECT_TRUE(finished);                              // stop returned after the handler
  EXPECT_EQ(call.get(), ICP_ERR_DISCONNECTED);        // the connection closed first
}

TEST(Rpc, QueuedRequestsAreDroppedOnStop) {
  TestServer s;
  std::atomic<int> runs{0};
  s.on("Slow", [&](auto, icp_reply*) {
    ++runs;
    std::this_thread::sleep_for(200ms);
    return ICP_OK;
  });
  s.start(1);
  TestClient c(s.endpoint());
  std::vector<std::future<int>> calls;
  for (int i = 0; i < 5; ++i) calls.push_back(std::async(std::launch::async, [&] { return c.call("Slow").status; }));
  ASSERT_TRUE(eventually([&] { return runs >= 1; }));
  std::this_thread::sleep_for(50ms);   // let the other requests queue up
  ASSERT_EQ(icp_server_stop(s.server), ICP_OK);
  for (auto& f : calls) EXPECT_EQ(f.get(), ICP_ERR_DISCONNECTED);
  EXPECT_LT(runs.load(), 5);
}

TEST(Rpc, StopFromHandlerIsRefusedDestroyIsDeferred) {
  icp_server* server = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server), ICP_OK);
  struct State {
    icp_server* server;
    std::atomic<int> stop_status{-1};
  } state{server};
  ASSERT_EQ(icp_server_register(server, "StopMe", [](const uint8_t*, size_t, icp_reply*, void* ud) -> int {
    auto* st = static_cast<State*>(ud);
    st->stop_status = icp_server_stop(st->server);
    return ICP_OK;
  }, &state), ICP_OK);
  ASSERT_EQ(icp_server_register(server, "DestroyMe", [](const uint8_t*, size_t, icp_reply*, void* ud) -> int {
    icp_server_destroy(static_cast<State*>(ud)->server);   // the server goes away after this handler
    return ICP_OK;
  }, &state), ICP_OK);
  ASSERT_EQ(icp_server_start(server, 2), ICP_OK);

  TestClient c(icp_server_endpoint(server));
  EXPECT_EQ(c.call("StopMe").status, ICP_OK);
  EXPECT_EQ(state.stop_status, ICP_ERR_STATE);
  const int status = c.call("DestroyMe").status;
  EXPECT_TRUE(status == ICP_OK || status == ICP_ERR_DISCONNECTED) << status;
  // The server is gone. A call on the old connection fails with DISCONNECTED; once it is
  // closed, the handle reconnects (task 3), which on Windows can take longer than the call's
  // 200 ms: TIMEOUT. Which one comes first depends on when the deferred destroy finishes.
  EXPECT_TRUE(eventually([&] {
    const int status = c.call("StopMe", {}, 200).status;
    return status == ICP_ERR_DISCONNECTED || status == ICP_ERR_TIMEOUT;
  }));
}

// ---- threads ----------------------------------------------------------------------

TEST(Rpc, HandlersRunOnWorkerThreadsInParallel) {
  TestServer s;
  std::mutex m;
  std::vector<std::thread::id> threads;
  std::atomic<int> running{0};
  std::atomic<int> max_running{0};
  s.on("Busy", [&](auto, icp_reply*) {
    {
      std::lock_guard lock(m);
      threads.push_back(std::this_thread::get_id());
    }
    const int now = ++running;
    int seen = max_running.load();
    while (now > seen && !max_running.compare_exchange_weak(seen, now)) {}
    std::this_thread::sleep_for(150ms);
    --running;
    return ICP_OK;
  });
  s.start(4);
  TestClient c(s.endpoint());

  const auto start = Clock::now();
  std::vector<std::future<int>> calls;
  for (int i = 0; i < 4; ++i) calls.push_back(std::async(std::launch::async, [&] { return c.call("Busy").status; }));
  for (auto& f : calls) EXPECT_EQ(f.get(), ICP_OK);
  const auto elapsed = Clock::now() - start;

  EXPECT_EQ(max_running.load(), 4);
  EXPECT_LT(elapsed, 500ms);   // 4 x 150 ms in parallel, not 600 ms in a row
  EXPECT_EQ(std::count(threads.begin(), threads.end(), std::this_thread::get_id()), 0);
}

TEST(Rpc, SlowHandlerDoesNotBlockUnknownMethodReplies) {
  // Unknown methods are answered on the I/O thread, even when all workers are busy.
  TestServer s;
  std::atomic<bool> release{false};
  s.on("Block", [&](auto, icp_reply*) {
    while (!release) std::this_thread::sleep_for(1ms);
    return ICP_OK;
  });
  s.start(1);
  TestClient c(s.endpoint());
  auto blocked = std::async(std::launch::async, [&] { return c.call("Block").status; });
  std::this_thread::sleep_for(50ms);
  EXPECT_EQ(c.call("Missing", {}, 1000).status, ICP_ERR_NOT_FOUND);
  release = true;
  EXPECT_EQ(blocked.get(), ICP_OK);
}

TEST(Rpc, ManyThreadsOneClient) {
  TestServer s;
  s.on("Echo", echo);
  s.start(2);
  TestClient c(s.endpoint());
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      for (int i = 0; i < 200; ++i) {
        const Bytes req = {static_cast<std::uint8_t>(t), static_cast<std::uint8_t>(i)};
        const auto r = c.call("Echo", req);
        if (r.status != ICP_OK || r.data != req) ++failures;
      }
    });
  }
  for (auto& t : threads) t.join();
  EXPECT_EQ(failures.load(), 0);
}

TEST(Rpc, CallTimesOutAndClientStaysUsable) {
  TestServer s;
  s.on("Slow", [](auto, icp_reply*) {
    std::this_thread::sleep_for(300ms);
    return ICP_OK;
  });
  s.on("Echo", echo);
  s.start();
  TestClient c(s.endpoint());
  const auto r = c.call("Slow", {}, 50);
  EXPECT_EQ(r.status, ICP_ERR_TIMEOUT);
  EXPECT_NE(r.error.find("Slow"), std::string::npos) << r.error;
  EXPECT_EQ(c.call("Echo", {5}).data, Bytes{5});
}

// ---- typed methods ------------------------------------------------------------------

namespace {

// int Measure(int channel, ref double gain, out string unit), optional 'average' (in).
const icp_param_desc kMeasure[] = {
    {"channel", ICP_T_I32, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 0},
    {"gain", ICP_T_F64, nullptr, nullptr, ICP_DIR_INOUT, ICP_PASS_VALUE, 0},
    {"unit", ICP_T_STRING, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0},
    {"average", ICP_T_I32, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 1},
};

icp_method_desc measure_desc() {
  icp_method_desc d{};
  d.struct_size = sizeof(icp_method_desc);
  d.method = "Measure";
  d.version = 1;
  d.params = kMeasure;
  d.param_count = std::size(kMeasure);
  d.result = {"", ICP_T_I32, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
  return d;
}

Bytes measure_request(std::uint64_t sig, int channel, double gain, std::optional<int> average = {}) {
  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("sig"));
  pk.pack(sig);
  pk.pack(std::string("a"));
  pk.pack_array(average ? 3 : 2);
  pk.pack(channel);
  pk.pack(gain);
  if (average) pk.pack(*average);
  return Bytes(b.data(), b.data() + b.size());
}

// Server side of Measure: copy-in of (channel, gain), copy-out of { r, o: [gain, unit] }.
int measure_handler(std::span<const std::uint8_t> req, icp_reply* reply) {
  const auto handle = msgpack::unpack(reinterpret_cast<const char*>(req.data()), req.size());
  const auto map = handle.get().as<std::map<std::string, msgpack::object>>();
  const auto args = map.at("a").as<std::vector<msgpack::object>>();
  const int channel = args.at(0).as<int>();
  const double gain = args.at(1).as<double>();
  const int average = args.size() > 2 ? args[2].as<int>() : 1;

  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("r"));
  pk.pack(channel * 10 + average);
  pk.pack(std::string("o"));
  pk.pack_array(2);
  pk.pack(gain * 1.5);   // in/out: changed value goes back
  pk.pack(std::string("mV"));
  return icp_reply_set(reply, reinterpret_cast<const uint8_t*>(b.data()), b.size());
}

}  // namespace

TEST(RpcTyped, CopyInCopyOut) {
  TestServer s;
  const auto desc = measure_desc();
  ASSERT_EQ(s.on_typed(desc, measure_handler), ICP_OK) << icp_last_error();
  s.start();
  std::uint64_t sig = 0;
  ASSERT_EQ(icp_method_signature(&desc, &sig), ICP_OK);

  TestClient c(s.endpoint());
  auto r = c.call("Measure", measure_request(sig, 3, 2.0));
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  const auto handle = msgpack::unpack(reinterpret_cast<const char*>(r.data.data()), r.data.size());
  const auto reply = handle.get().as<std::map<std::string, msgpack::object>>();
  EXPECT_EQ(reply.at("r").as<int>(), 31);
  const auto out = reply.at("o").as<std::vector<msgpack::object>>();
  ASSERT_EQ(out.size(), 2u);
  EXPECT_DOUBLE_EQ(out[0].as<double>(), 3.0);
  EXPECT_EQ(out[1].as<std::string>(), "mV");

  // The optional trailing argument may be sent.
  r = c.call("Measure", measure_request(sig, 3, 2.0, 4));
  ASSERT_EQ(r.status, ICP_OK) << r.error;
}

TEST(RpcTyped, SignatureMismatchIsRejectedBeforeTheHandler) {
  TestServer s;
  std::atomic<int> calls{0};
  ASSERT_EQ(s.on_typed(measure_desc(), [&](auto req, icp_reply* reply) {
    ++calls;
    return measure_handler(req, reply);
  }), ICP_OK);
  s.start();
  TestClient c(s.endpoint());

  // A caller with version 2 of the method (different definition).
  auto other = measure_desc();
  other.version = 2;
  std::uint64_t wrong = 0;
  ASSERT_EQ(icp_method_signature(&other, &wrong), ICP_OK);
  auto r = c.call("Measure", measure_request(wrong, 1, 1.0));
  EXPECT_EQ(r.status, ICP_ERR_PROTOCOL);
  EXPECT_NE(r.error.find("signature mismatch"), std::string::npos) << r.error;

  std::uint64_t sig = 0;
  const auto desc = measure_desc();
  icp_method_signature(&desc, &sig);
  r = c.call("Measure", Bytes{0x82, 0xa3, 's', 'i', 'g', 0x01, 0xa1, 'a', 0x90});   // sig 1, no args
  EXPECT_EQ(r.status, ICP_ERR_PROTOCOL);

  msgpack::sbuffer b;   // right signature, one argument only
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("sig"));
  pk.pack(sig);
  pk.pack(std::string("a"));
  pk.pack_array(1);
  pk.pack(1);
  r = c.call("Measure", Bytes(b.data(), b.data() + b.size()));
  EXPECT_EQ(r.status, ICP_ERR_PROTOCOL);
  EXPECT_NE(r.error.find("expects 2 to 3 argument(s), got 1"), std::string::npos) << r.error;

  r = c.call("Measure", Bytes{1, 2, 3});   // not MessagePack map
  EXPECT_EQ(r.status, ICP_ERR_PROTOCOL);

  EXPECT_EQ(calls.load(), 0);
}

TEST(RpcTyped, RegistrationIsValidated) {
  TestServer s;
  auto d = measure_desc();
  d.struct_size = 4;
  EXPECT_EQ(s.on_typed(d, measure_handler), ICP_ERR_INVALID_ARG);
  icp_param_desc p[4] = {kMeasure[0], kMeasure[1], kMeasure[2], kMeasure[3]};
  d = measure_desc();
  d.params = p;
  p[0].pass = ICP_PASS_REMOTE_REF;
  EXPECT_EQ(s.on_typed(d, measure_handler), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("by value"), std::string::npos) << icp_last_error();
  EXPECT_EQ(icp_server_register_typed(s.server, nullptr, trampoline, nullptr), ICP_ERR_INVALID_ARG);

  // Typed and untyped names share one registry.
  ASSERT_EQ(s.on_typed(measure_desc(), measure_handler), ICP_OK);
  EXPECT_EQ(s.on("Measure", echo), ICP_ERR_INVALID_ARG);
}

// ---- latency -------------------------------------------------------------------------

TEST(Rpc, DispatchLatency) {
  TestServer s;
  s.on("Echo", echo);
  s.start();
  TestClient c(s.endpoint());
  const Bytes req(64, 0x5a);
  for (int i = 0; i < 500; ++i) c.call("Echo", req);   // warm up

  std::vector<double> us;
  for (int i = 0; i < 3000; ++i) {
    const auto t0 = Clock::now();
    const auto r = c.call("Echo", req);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    ASSERT_EQ(r.status, ICP_OK);
  }
  std::sort(us.begin(), us.end());
  std::printf("[ latency  ] C API 64-byte echo with dispatch: p50 %.0f us, p99 %.0f us\n",
              us[us.size() / 2], us[us.size() * 99 / 100]);
}
