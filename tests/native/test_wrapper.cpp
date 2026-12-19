// Phase 1, task 6: the header-only C++ wrapper icp.hpp. Uses only the public headers
// and the DLL, like an application would.

#include "icp.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <random>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

struct MoveResult {
  int code = 0;
  double position = 0;
  MSGPACK_DEFINE(code, position)
};
ICP_STRUCT_NAME(MoveResult, "MoveResult");

namespace {

// int Measure(int channel, ref double gain, out string unit) - report Section 22.5
const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> Measure{
    "Measure", 1, {"channel", "gain", "unit"}};

const icp::Method<MoveResult(double, double)> MoveTo{"MoveTo", 1, {"target", "speed"}};
const icp::Method<void(icp::Out<std::vector<double>>, icp::Out<std::map<std::string, int>>)> Snapshot{"Snapshot"};

int measure(int channel, double& gain, std::string& unit) {
  if (channel == 99) throw std::runtime_error("no channel 99");
  gain *= 1.5;
  unit = "mV";
  return channel * 10;
}

// The default server exists once per process: every test uses this one.
const std::string& default_peer() {
  static const std::string peer = [] {
    icp::serve("Add", [](int a, int b) { return a + b; });
    icp::serve("Concat", [](const std::string& a, std::vector<std::string> parts) {
      std::string out = a;
      for (const auto& p : parts) out += p;
      return out;
    });
    icp::serve("Fail", [](int) -> int { throw std::runtime_error("sensor 3 is offline"); });
    icp::serve("Nothing", [] {});
    icp::serve_raw("Raw", [](std::span<const std::uint8_t> req) {
      icp::bytes out(req.rbegin(), req.rend());
      return out;
    });
    icp::serve(Measure, measure);
    icp::serve(MoveTo, [](double target, double speed) { return MoveResult{speed > 0 ? 0 : 1, target}; });
    icp::serve(Snapshot, [](std::vector<double>& values, std::map<std::string, int>& counts) {
      values = {1.5, 2.5};
      counts = {{"ok", 3}};
    });
    icp::listen("tcp://127.0.0.1:0");
    return icp::listen_endpoint();
  }();
  return peer;
}

}  // namespace

// ---- dynamic calls ---------------------------------------------------------------------------

TEST(Wrapper, OneLineCall) {
  EXPECT_EQ(icp::call<int>(default_peer(), "Add", 2, 3), 5);
  EXPECT_EQ(icp::call<std::string>(default_peer(), "Concat", std::string("a"),
                                   std::vector<std::string>{"b", "c"}),
            "abc");
  icp::call(default_peer(), "Nothing");   // void
}

TEST(Wrapper, RemoteErrorBecomesException) {
  try {
    icp::call<int>(default_peer(), "Fail", 1);
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_STREQ(ex.what(), "sensor 3 is offline");
    EXPECT_EQ(ex.status(), ICP_ERR_REMOTE);
  }
}

TEST(Wrapper, WrongArgumentsAreReported) {
  try {
    icp::call<int>(default_peer(), "Add", 2);   // one argument short
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_NE(std::string(ex.what()).find("expects 2 argument"), std::string::npos) << ex.what();
  }
  try {
    icp::call<int>(default_peer(), "Add", std::string("x"), 3);
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_NE(std::string(ex.what()).find("argument 1 has the wrong type"), std::string::npos) << ex.what();
  }
}

TEST(Wrapper, OtherFailuresCarryTheirStatus) {
  try {
    icp::call<int>(default_peer(), "Missing");
    FAIL() << "no exception";
  } catch (const icp::remote_error&) {
    FAIL() << "not a remote error";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_NOT_FOUND);
  }
  EXPECT_THROW(icp::call<std::string>(default_peer(), "Add", 1, 2), icp::error);   // reply is not a string
  try {
    icp::call<std::string>(default_peer(), "Add", 1, 2);
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_PROTOCOL);
  }
}

TEST(Wrapper, RawBytes) {
  const icp::bytes req = {1, 2, 3};
  EXPECT_EQ(icp::call_raw(default_peer(), "Raw", req), (icp::bytes{3, 2, 1}));
}

TEST(Wrapper, Proxy) {
  const auto dev = icp::proxy(default_peer(), 2000);
  EXPECT_EQ(dev.call<int>("Add", 40, 2), 42);
  EXPECT_EQ(dev.timeout_ms(), 2000);
}

// ---- typed methods ---------------------------------------------------------------------------

TEST(Wrapper, MethodDescriptorMatchesTheGoldenHash) {
  // Same value as the C API test (Signature.CanonicalTextAndGoldenHash): the wrapper builds
  // the same descriptor from the C++ types.
  EXPECT_EQ(Measure.signature(), 0x32ca1932fce7092full);
  const auto& d = Measure.desc();
  ASSERT_EQ(d.param_count, 3u);
  EXPECT_STREQ(d.params[1].name, "gain");
  EXPECT_EQ(d.params[1].dir, ICP_DIR_INOUT);
  EXPECT_EQ(d.params[2].type, ICP_T_STRING);
  EXPECT_EQ(d.result.type, ICP_T_I32);
}

TEST(Wrapper, TypeMapping) {
  const icp::Method<void(std::int64_t, std::uint32_t, std::uint64_t, float, bool, std::vector<double>,
                         std::map<std::string, int>, icp::bytes, MoveResult, std::vector<MoveResult>, short)>
      m{"Types"};
  const auto& p = m.desc().params;
  EXPECT_EQ(p[0].type, ICP_T_I64);
  EXPECT_EQ(p[1].type, ICP_T_I64);
  EXPECT_EQ(p[2].type, ICP_T_U64);
  EXPECT_EQ(p[3].type, ICP_T_F64);
  EXPECT_EQ(p[4].type, ICP_T_BOOL);
  EXPECT_EQ(p[5].type, ICP_T_ARRAY);
  EXPECT_STREQ(p[5].type_text, "array<f64>");
  EXPECT_EQ(p[6].type, ICP_T_MAP);
  EXPECT_STREQ(p[6].type_text, "map<string,i32>");
  EXPECT_EQ(p[7].type, ICP_T_BYTES);
  EXPECT_EQ(p[8].type, ICP_T_STRUCT);
  EXPECT_STREQ(p[8].type_name, "MoveResult");
  EXPECT_STREQ(p[8].type_text, "struct:MoveResult");
  EXPECT_STREQ(p[9].type_text, "array<struct:MoveResult>");
  EXPECT_EQ(p[10].type, ICP_T_I32);
  EXPECT_STREQ(p[0].name, "p1");
  EXPECT_EQ(m.desc().result.type, ICP_T_VOID);

  using Bad = icp::Method<int(int)>;
  EXPECT_THROW(Bad("Bad", 1, {"a", "b"}), icp::error);   // two names for one parameter
  using BadKey = icp::Method<void(std::map<double, int>)>;
  EXPECT_THROW(BadKey("BadKey"), icp::error);             // map keys: bool, integers or string
}

// The full type is in the signature, the same in every language: the C# and Python tests
// check the same golden value for this method.
TEST(Wrapper, NestedTypesAreInTheSignature) {
  const icp::Method<icp::bytes(std::vector<int>, std::vector<std::vector<int>>, std::vector<MoveResult>,
                               std::map<std::string, double>)>
      lists{"Lists"};
  EXPECT_EQ(lists.signature(), 0xc001b71998440f86ull);   // see test_signature.cpp

  // Caller and server that differ only in an element type no longer match.
  const icp::Method<icp::bytes(std::vector<int>, std::vector<std::vector<std::int64_t>>, std::vector<MoveResult>,
                               std::map<std::string, double>)>
      other{"Lists"};
  EXPECT_NE(other.signature(), lists.signature());
}

TEST(Wrapper, CopyInCopyOut) {
  double gain = 2.0;
  std::string unit;
  const int code = Measure.call(default_peer(), 3, gain, unit);
  EXPECT_EQ(code, 30);
  EXPECT_DOUBLE_EQ(gain, 3.0);   // in/out: changed by the server
  EXPECT_EQ(unit, "mV");         // out: written by the server
}

// A typed proxy: a struct of bound methods (what the code generator will write).
struct DeviceProxy {
  explicit DeviceProxy(const std::string& peer) : Measure(::Measure.bind(peer)), MoveTo(::MoveTo.bind(peer)) {}
  icp::Bound<decltype(::Measure)> Measure;
  icp::Bound<decltype(::MoveTo)> MoveTo;
};

TEST(Wrapper, BoundMethodsAndProxyStruct) {
  const auto measure = Measure.bind(default_peer());
  double gain = 2.0;
  std::string unit;
  EXPECT_EQ(measure(3, gain, unit), 30);
  EXPECT_DOUBLE_EQ(gain, 3.0);
  EXPECT_EQ(unit, "mV");
  EXPECT_EQ(measure.peer(), default_peer());
  EXPECT_EQ(measure.method().signature(), Measure.signature());

  DeviceProxy device(default_peer());
  gain = 2.0;
  EXPECT_EQ(device.Measure(1, gain, unit), 10);
  const MoveResult moved = device.MoveTo(7.5, 1.0);
  EXPECT_EQ(moved.code, 0);
  EXPECT_DOUBLE_EQ(moved.position, 7.5);
  EXPECT_THROW(device.Measure(99, gain, unit), icp::remote_error);

  icp::Client client(default_peer());
  const auto through_client = Measure.bind(client);
  gain = 2.0;
  EXPECT_EQ(through_client(4, gain, unit), 40);
  EXPECT_EQ(through_client.peer(), "");
  static_assert(std::is_same_v<icp::Bound<decltype(Measure)>, std::remove_const_t<decltype(measure)>>);
}

TEST(Wrapper, FailedTypedCallLeavesArgumentsUnchanged) {
  double gain = 2.0;
  std::string unit = "unchanged";
  EXPECT_THROW(Measure.call(default_peer(), 99, gain, unit), icp::remote_error);
  EXPECT_DOUBLE_EQ(gain, 2.0);
  EXPECT_EQ(unit, "unchanged");
}

TEST(Wrapper, SignatureMismatchIsAProtocolError) {
  // A caller built against version 2 of Measure.
  const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> MeasureV2{"Measure", 2};
  double gain = 2.0;
  std::string unit;
  try {
    MeasureV2.call(default_peer(), 1, gain, unit);
    FAIL() << "no exception";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_PROTOCOL);
    EXPECT_NE(std::string(ex.what()).find("signature mismatch"), std::string::npos) << ex.what();
  }
  EXPECT_DOUBLE_EQ(gain, 2.0);
}

TEST(Wrapper, StructsAndContainers) {
  const MoveResult r = MoveTo.call(default_peer(), 12.5, 100.0);
  EXPECT_EQ(r.code, 0);
  EXPECT_DOUBLE_EQ(r.position, 12.5);

  std::vector<double> values;
  std::map<std::string, int> counts;
  Snapshot.call(default_peer(), values, counts);
  EXPECT_EQ(values, (std::vector<double>{1.5, 2.5}));
  EXPECT_EQ(counts.at("ok"), 3);
}

TEST(Wrapper, TimeoutPerMethod) {
  EXPECT_EQ(Measure.timeout_ms(), icp::kDefaultCallTimeoutMs);
  const auto quick = Measure.with_timeout(250);
  EXPECT_EQ(quick.timeout_ms(), 250);
  EXPECT_EQ(quick.signature(), Measure.signature());
  double gain = 1.0;
  std::string unit;
  EXPECT_EQ(quick.call(default_peer(), 1, gain, unit), 10);
}

// ---- level 2 objects ----------------------------------------------------------------------------

TEST(Wrapper, ServerAndClientObjects) {
  icp::Server server("tcp://127.0.0.1:0", "secret");
  std::atomic<int> notified{0};
  server.on("Add", [](int a, int b) { return a + b; })
      .on(Measure, measure)
      .on("Tick", [&](int n) { notified += n; })
      .on_raw("Raw", [](std::span<const std::uint8_t> req) { return icp::bytes(req.begin(), req.end()); });
  EXPECT_EQ(server.endpoint(), "");
  server.start(2);
  ASSERT_NE(server.endpoint(), "");

  EXPECT_THROW(server.on("Late", [] {}), icp::error);   // after start

  icp::Client client(server.endpoint(), "secret");
  EXPECT_EQ(client.call<int>("Add", 20, 22), 42);
  double gain = 4.0;
  std::string unit;
  EXPECT_EQ(Measure.call(client, 2, gain, unit), 20);
  EXPECT_DOUBLE_EQ(gain, 6.0);
  client.notify("Tick", 5);
  for (int i = 0; i < 200 && notified < 5; ++i) std::this_thread::sleep_for(5ms);
  EXPECT_EQ(notified.load(), 5);

  icp::Client moved = std::move(client);   // handles move, the old object is empty
  EXPECT_EQ(moved.call<int>("Add", 1, 1), 2);
  EXPECT_EQ(client.handle(), nullptr);

  try {
    icp::Client intruder(server.endpoint(), "guess");
    FAIL() << "connected without the token";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_AUTH);
  }
  server.stop();
  EXPECT_THROW(moved.call<int>("Add", 1, 1), icp::error);
}

TEST(Wrapper, DuplicateRegistrationThrows) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on("Add", [](int a, int b) { return a + b; });
  try {
    server.on("Add", [](int a) { return a; });
    FAIL() << "no exception";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_INVALID_ARG);
  }
  EXPECT_THROW(icp::Server("not an endpoint"), icp::error);
}

TEST(Wrapper, ClientTimeout) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on("Sleep", [](int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return ms;
  });
  server.start();
  icp::Client client(server.endpoint());
  client.set_timeout(50);
  try {
    client.call<int>("Sleep", 300);
    FAIL() << "no timeout";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_TIMEOUT);
  }
  client.set_timeout(2000);
  EXPECT_EQ(client.call<int>("Sleep", 1), 1);
}

// ---- heartbeats and reconnect (Phase 3, task 3) ---------------------------------------------

TEST(Wrapper, HeartbeatSettings) {
  try {
    icp::set_heartbeat(3000, 1000);
    FAIL() << "interval above timeout accepted";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_INVALID_ARG);
  }
  icp::set_heartbeat(0, 0);
  icp::set_heartbeat(1000, 3000);
}

TEST(Wrapper, ClientConnectsAgainAfterTheServerRestarted) {
  icp::set_heartbeat(100, 600);
  auto server = std::make_unique<icp::Server>("tcp://127.0.0.1:0");
  server->on("Add", [](int a, int b) { return a + b; });
  server->start();
  const std::string endpoint = server->endpoint();
  icp::Client client(endpoint);
  EXPECT_EQ(client.call<int>("Add", 1, 2), 3);

  server.reset();   // the connection closes
  client.set_timeout(500);
  try {
    client.call<int>("Add", 1, 2);
    FAIL() << "call without a server";
  } catch (const icp::error& ex) {
    // The call connects again and nothing listens: refused at once on Linux, retried for
    // about 2 s on Windows, so the call may time out first.
    EXPECT_TRUE(ex.status() == ICP_ERR_DISCONNECTED || ex.status() == ICP_ERR_TIMEOUT) << ex.what();
  }
  client.set_timeout(2000);

  // A new server on the same endpoint: the same client connects again.
  for (int attempt = 0; attempt < 50 && !server; ++attempt) {
    try {
      server = std::make_unique<icp::Server>(endpoint);
      server->on("Add", [](int a, int b) { return a + b; });
      server->start();
    } catch (const icp::error&) {
      server.reset();   // port not free yet
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
  ASSERT_TRUE(server) << "could not listen on " << endpoint << " again";
  EXPECT_EQ(client.call<int>("Add", 20, 22), 42);
  icp::set_heartbeat(1000, 3000);
}

// ---- asynchronous calls (Phase 3) ------------------------------------------------------------

TEST(Wrapper, AsyncDynamicCalls) {
  std::vector<std::future<int>> sums;
  for (int i = 0; i < 50; ++i) sums.push_back(icp::call_async<int>(default_peer(), "Add", i, 1000));
  for (int i = 0; i < 50; ++i) EXPECT_EQ(sums[i].get(), i + 1000);
  icp::call_async(default_peer(), "Nothing").get();   // std::future<void>
  EXPECT_EQ(icp::call_raw_async(default_peer(), "Raw", icp::bytes{1, 2}).get(), (icp::bytes{2, 1}));
  EXPECT_EQ(icp::proxy(default_peer()).call_async<int>("Add", 40, 2).get(), 42);
}

TEST(Wrapper, AsyncErrorsComeFromGet) {
  auto failing = icp::call_async<int>(default_peer(), "Fail", 1);
  EXPECT_THROW(failing.get(), icp::remote_error);
  auto missing = icp::call_async<int>(default_peer(), "Missing");
  try {
    missing.get();
    FAIL() << "no exception";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_NOT_FOUND);
  }
  auto bad_peer = icp::call_async<int>("pc-b", "Add", 1, 2);   // not started: still a future
  EXPECT_THROW(bad_peer.get(), icp::error);
  auto wrong_type = icp::call_async<std::string>(default_peer(), "Add", 1, 2);
  EXPECT_THROW(wrong_type.get(), icp::error);
}

TEST(Wrapper, AsyncTypedCalls) {
  auto reply = Measure.call_async(default_peer(), 2, 4.0);   // in and in/out values
  auto [code, gain, unit] = reply.get();
  EXPECT_EQ(code, 20);
  EXPECT_DOUBLE_EQ(gain, 6.0);
  EXPECT_EQ(unit, "mV");
  static_assert(std::is_same_v<decltype(Measure)::async_result, std::tuple<int, double, std::string>>);

  const MoveResult moved = MoveTo.call_async(default_peer(), 2.5, 1.0).get();   // no out values: R itself
  EXPECT_DOUBLE_EQ(moved.position, 2.5);

  auto [values, counts] = Snapshot.call_async(default_peer()).get();   // void with out values
  EXPECT_EQ(values, (std::vector<double>{1.5, 2.5}));
  EXPECT_EQ(counts.at("ok"), 3);

  EXPECT_THROW(Measure.call_async(default_peer(), 99, 1.0).get(), icp::remote_error);
  auto bound = Measure.bind(default_peer());
  EXPECT_EQ(std::get<0>(bound.async(3, 1.0).get()), 30);
}

TEST(Wrapper, AsyncOnAClient) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on("Sleep", [](int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
    return ms;
  });
  server.on(Measure, measure);
  server.start(4);
  icp::Client client(server.endpoint());
  const auto start = std::chrono::steady_clock::now();
  auto a = client.call_async<int>("Sleep", 200);
  auto b = client.call_async<int>("Sleep", 200);
  EXPECT_EQ(a.get() + b.get(), 400);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 380ms);   // ran at the same time
  EXPECT_EQ(std::get<1>(Measure.call_async(client, 1, 2.0).get()), 3.0);

  client.set_timeout(50);
  auto late = client.call_async<int>("Sleep", 300);
  try {
    late.get();
    FAIL() << "no timeout";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_TIMEOUT);
  }
}

// ---- asynchronous handlers (Phase 3, task 2) ----------------------------------------------

TEST(Wrapper, AsyncHandlersAnswerLater) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on_async("SlowAdd", [](icp::Respond<int> respond, int a, int b) {
    std::thread([respond, a, b] {
      std::this_thread::sleep_for(200ms);
      respond(a + b);
    }).detach();
  });
  server.on_async("Ping", [](icp::Respond<void> respond) { respond(); });
  server.on_raw_async("RawLater", [](std::span<const std::uint8_t> req, icp::Reply reply) {
    icp::bytes out(req.rbegin(), req.rend());
    std::thread([reply, out] { reply.set(out); }).detach();
  });
  server.start(1);   // one worker: the four slow calls overlap only if it is free
  icp::Client client(server.endpoint());
  const auto start = std::chrono::steady_clock::now();
  std::vector<std::future<int>> sums;
  for (int i = 0; i < 4; ++i) sums.push_back(client.call_async<int>("SlowAdd", i, 10));
  for (int i = 0; i < 4; ++i) EXPECT_EQ(sums[i].get(), i + 10);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 600ms);
  client.call("Ping");
  EXPECT_EQ(client.call_raw("RawLater", icp::bytes{1, 2, 3}), (icp::bytes{3, 2, 1}));
}

TEST(Wrapper, AsyncTypedHandlers) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on_async(Measure, [](icp::Respond<std::tuple<int, double, std::string>> respond, int channel, double gain) {
    std::thread([=] {
      if (channel == 99) return respond.fail("no channel 99");
      respond({channel * 10, gain * 1.5, "mV"});
    }).detach();
  });
  server.on_async(MoveTo, [](icp::Respond<MoveResult> respond, double target, double speed) {
    respond(MoveResult{speed > 0 ? 0 : 1, target});
  });
  server.on_async(Snapshot, [](icp::Respond<std::tuple<std::vector<double>, std::map<std::string, int>>> respond) {
    respond({{1.5}, {{"ok", 1}}});
  });
  server.start(1);
  icp::Client client(server.endpoint());

  double gain = 4.0;
  std::string unit;
  EXPECT_EQ(Measure.call(client, 2, gain, unit), 20);   // a synchronous caller sees no difference
  EXPECT_DOUBLE_EQ(gain, 6.0);
  EXPECT_EQ(unit, "mV");
  EXPECT_THROW(Measure.call(client, 99, gain, unit), icp::remote_error);
  EXPECT_DOUBLE_EQ(MoveTo.call(client, 3.5, 1.0).position, 3.5);
  std::vector<double> values;
  std::map<std::string, int> counts;
  Snapshot.call(client, values, counts);
  EXPECT_EQ(values, std::vector<double>{1.5});
}

TEST(Wrapper, AsyncHandlerErrors) {
  icp::Server server("tcp://127.0.0.1:0");
  server.on_async("Throws", [](icp::Respond<int>, int) { throw std::runtime_error("bad input"); });
  server.on_async("Drops", [](icp::Respond<int>) {});   // never answers
  std::atomic<int> second_status{0};
  server.on_async("Twice", [&](icp::Respond<int> respond) {
    respond(1);
    try {
      respond(2);
    } catch (const icp::error& ex) {
      second_status = ex.status();
    }
  });
  server.start(1);
  icp::Client client(server.endpoint());
  try {
    client.call<int>("Throws", 1);
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_STREQ(ex.what(), "bad input");
  }
  try {
    client.call<int>("Drops");
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_NE(std::string(ex.what()).find("did not finish"), std::string::npos) << ex.what();
  }
  EXPECT_EQ(client.call<int>("Twice"), 1);
  // The caller has the first reply; the handler's second respond() may not have run yet.
  for (int i = 0; i < 400 && second_status == 0; ++i) std::this_thread::sleep_for(5ms);
  EXPECT_EQ(second_status.load(), ICP_ERR_STATE);
  EXPECT_THROW(client.call<int>("Throws", std::string("x")), icp::remote_error);   // argument error, at once
}

// A -> B -> A with one worker on A (report Section 25.4): A's asynchronous handler calls B
// with call_then and answers from the continuation, so A's worker can serve B's call back.
TEST(Wrapper, AsyncHandlerChainCallsBackIntoTheCaller) {
  icp::Server a("tcp://127.0.0.1:0");
  icp::Server b("tcp://127.0.0.1:0");
  std::string a_endpoint;
  std::string b_endpoint;
  a.on("Inner", [](int x) { return x + 1; });
  a.on_async("Outer", [&b_endpoint](icp::Respond<int> respond, int x) {
    icp::call_then<int>(b_endpoint, "Middle",
                        [respond](std::future<int> f) {
                          try {
                            respond(f.get() * 10);
                          } catch (...) {
                            respond.fail(std::current_exception());
                          }
                        },
                        x);
  });
  b.on("Middle", [&a_endpoint](int x) { return icp::call<int>(a_endpoint, "Inner", x * 2); });
  a.start(1);
  b.start(1);
  a_endpoint = a.endpoint();
  b_endpoint = b.endpoint();
  icp::Client client(a_endpoint);
  EXPECT_EQ(client.call<int>("Outer", 5), 110);   // ((5 * 2) + 1) * 10

  // The typed continuation form.
  icp::Server m("tcp://127.0.0.1:0");
  m.on(Measure, measure);
  m.start();
  std::promise<int> code;
  Measure.call_then(m.endpoint(), [&code](auto f) { code.set_value(std::get<0>(f.get())); }, 3, 1.0);
  EXPECT_EQ(code.get_future().get(), 30);
}

// ---- latency ------------------------------------------------------------------------------------

TEST(Wrapper, TypedCallLatency) {
  double gain = 1.0;
  std::string unit;
  for (int i = 0; i < 500; ++i) Measure.call(default_peer(), 1, gain, unit);
  std::vector<double> us;
  for (int i = 0; i < 3000; ++i) {
    gain = 1.0;
    const auto t0 = std::chrono::steady_clock::now();
    Measure.call(default_peer(), 1, gain, unit);
    us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(us.begin(), us.end());
  std::printf("[ latency  ] typed Measure call through icp.hpp: p50 %.0f us, p99 %.0f us\n", us[us.size() / 2],
              us[us.size() * 99 / 100]);
}

// ---- call chaining (Phase 3, task 4) ----------------------------------------------------

TEST(Wrapper, CallChain) {
  EXPECT_TRUE(icp::CallChain::current().empty());   // not handling a call
  EXPECT_EQ(icp::CallChain::current().trace(), "");
  EXPECT_FALSE(icp::CallChain::current().remaining());

  icp::Server server("tcp://127.0.0.1:0");
  std::string peer;
  auto describe = [] {
    const auto chain = icp::CallChain::current();
    return chain.trace() + " " + std::to_string(chain.hop()) + " " +
           std::to_string(chain.remaining() ? chain.remaining()->count() : -1);
  };
  server.on("Here", [&] { return describe(); });
  server.on("Relay", [&] {
    const std::string own = describe();   // before the nested call: the order of + operands is unspecified
    return own + ";" + icp::call<std::string>(peer, "Here");
  });
  server.on_async("AsyncRelay", [&](icp::Respond<std::string> respond) {
    const std::string own = describe();
    icp::call_then<std::string>(peer, "Here", [respond, own](std::future<std::string> f) {
      respond(own + ";" + f.get());
    });
  });
  server.on("Thread", [&] {
    const auto chain = icp::CallChain::current();
    const std::string own = describe();
    std::string nested;
    std::thread([&] {
      icp::ChainScope in(chain);
      nested = icp::call<std::string>(peer, "Here");
    }).join();
    return own + ";" + nested;
  });
  server.on("Detect", []() -> int { throw std::runtime_error("model not loaded"); });
  server.on("Inspect", [&] { return icp::call<int>(peer, "Detect"); });   // the error passes through
  server.start(4);
  peer = server.endpoint();
  icp::Client client(peer);

  for (const char* method : {"Relay", "AsyncRelay", "Thread"}) {
    const auto text = client.call<std::string>(method);
    const auto split = text.find(';');
    ASSERT_NE(split, std::string::npos) << text;
    std::istringstream own(text.substr(0, split)), nested(text.substr(split + 1));
    std::string own_trace, nested_trace;
    int own_hop = -1, nested_hop = -1, own_left = 0, nested_left = 0;
    own >> own_trace >> own_hop >> own_left;
    nested >> nested_trace >> nested_hop >> nested_left;
    EXPECT_EQ(own_trace.size(), 16u) << method << ": " << text;
    EXPECT_EQ(nested_trace, own_trace) << method << ": " << text;
    EXPECT_EQ(own_hop, 0) << method;
    EXPECT_EQ(nested_hop, 1) << method;
    EXPECT_GT(nested_left, 0) << method << ": " << text;   // the client's default timeout, cut at each hop
    EXPECT_LE(nested_left, own_left) << method << ": " << text;
  }
  try {
    client.call<int>("Inspect");
    FAIL() << "no exception";
  } catch (const icp::remote_error& ex) {
    EXPECT_EQ(std::string(ex.what()), "Inspect \xE2\x86\x90 Detect: model not loaded");
  }
}

// ---- cancellation (Phase 3, task 5) -----------------------------------------------------

TEST(Wrapper, Cancellation) {
  EXPECT_FALSE(icp::CallChain::current().cancelled());
  EXPECT_THROW(icp::CallChain().cancel(), icp::error);

  icp::Server server("tcp://127.0.0.1:0");
  std::atomic<bool> poll_saw{false}, callback_saw{false};
  server.on("Poll", [&] {
    const auto until = std::chrono::steady_clock::now() + 5s;
    while (std::chrono::steady_clock::now() < until && !icp::CallChain::current().cancelled())
      std::this_thread::sleep_for(5ms);
    poll_saw = icp::CallChain::current().cancelled();
    return 0;
  });
  server.on_async("Hold", [&](icp::Respond<int> respond) {
    icp::CallChain::current().on_cancel([&, respond](bool cancelled) {
      callback_saw = cancelled;
      if (cancelled) respond.fail("cancelled");
    });
  });
  server.start(4);
  const std::string peer = server.endpoint();

  auto chain = icp::CallChain::start();
  EXPECT_FALSE(chain.cancelled());
  EXPECT_EQ(chain.hop(), 0);
  std::future<int> poll, hold;
  {
    icp::ChainScope in(chain);
    poll = icp::call_async<int>(peer, "Poll");
    hold = icp::call_async<int>(peer, "Hold");
  }
  std::this_thread::sleep_for(100ms);
  const auto start = std::chrono::steady_clock::now();
  chain.cancel();
  for (auto* f : {&poll, &hold}) {
    try {
      f->get();
      FAIL() << "no exception";
    } catch (const icp::error& ex) {
      EXPECT_EQ(ex.status(), ICP_ERR_CANCELLED) << ex.what();
    }
  }
  EXPECT_LT(std::chrono::steady_clock::now() - start, 1s);
  EXPECT_TRUE(chain.cancelled());
  for (int i = 0; i < 200 && !(poll_saw && callback_saw); ++i) std::this_thread::sleep_for(10ms);
  EXPECT_TRUE(poll_saw.load());
  EXPECT_TRUE(callback_saw.load());

  try {   // later calls in the chain fail at once
    icp::ChainScope in(chain);
    icp::call<int>(peer, "Poll");
    FAIL() << "no exception";
  } catch (const icp::error& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_CANCELLED);
  }
}

// ---- remote objects (Phase 3, task 6) ---------------------------------------------------

namespace {

std::atomic<int> g_cameras_alive{0};

struct Camera {
  explicit Camera(int i) : index(i) { ++g_cameras_alive; }
  ~Camera() { --g_cameras_alive; }
  int grab(int exposure) { return index * 100 + exposure + ++frames; }
  int index;
  std::atomic<int> frames{0};
};

}  // namespace

TEST(Wrapper, RemoteObjects) {
  g_cameras_alive = 0;
  icp::Server server("tcp://127.0.0.1:0");
  const auto camera = icp::Class<Camera>()
                          .on("Grab", &Camera::grab)
                          .on("Frames", [](Camera& c) { return c.frames.load(); })
                          .on("Twin", [](Camera& c, int offset) {   // an object returning an object
                            return icp::Object(std::make_shared<Camera>(c.index + offset),
                                               icp::Class<Camera>().on("Grab", &Camera::grab));
                          });
  server.on("Open", [&](int index) { return icp::Object(std::make_shared<Camera>(index), camera); });
  server.on_async("OpenLater", [&](icp::Respond<icp::Object> respond, int index) {
    std::thread([respond, index, &camera] { respond(icp::Object(std::make_shared<Camera>(index), camera)); }).detach();
  });
  server.start(4);
  const std::string peer = server.endpoint();
  auto count = [&] { return icp_server_object_count(server.handle()); };
  auto eventually = [](auto condition) {
    for (int i = 0; i < 300 && !condition(); ++i) std::this_thread::sleep_for(10ms);
    return condition();
  };

  {
    icp::Ref cam = icp::call<icp::Ref>(peer, "Open", 3);   // through the pool
    ASSERT_TRUE(cam);
    EXPECT_TRUE(cam.bound());
    EXPECT_EQ(cam.call<int>("Grab", 20), 321);
    EXPECT_EQ(cam.call_async<int>("Grab", 20).get(), 322);
    EXPECT_EQ(cam.call<int>("Frames"), 2);
    icp::Ref copy = cam;   // copies share the object
    EXPECT_EQ(copy.id(), cam.id());
    try {
      cam.call<int>("Nope");
      FAIL() << "no exception";
    } catch (const icp::remote_error& ex) {
      EXPECT_NE(std::string(ex.what()).find("no method 'Nope'"), std::string::npos) << ex.what();
    }
    icp::Ref twin = cam.call<icp::Ref>("Twin", 4);   // a ref returned by an object
    EXPECT_EQ(twin.call<int>("Grab", 0), 701);
    EXPECT_EQ(count(), 2);
    EXPECT_EQ(g_cameras_alive, 2);
  }   // the last copies release both
  EXPECT_TRUE(eventually([&] { return count() == 0 && g_cameras_alive == 0; }));

  {
    icp::Client client(peer);
    icp::Ref later = client.call<icp::Ref>("OpenLater", 5);   // exported through a deferred reply
    EXPECT_EQ(later.call<int>("Grab", 1), 502);
    icp::Ref async = client.call_async<icp::Ref>("Open", 6).get();
    EXPECT_EQ(async.call<int>("Grab", 0), 601);
    async.release();
    EXPECT_TRUE(eventually([&] { return count() == 1; }));
    try {
      async.call<int>("Grab", 0);
      FAIL() << "no exception";
    } catch (const icp::error& ex) {
      EXPECT_EQ(ex.status(), ICP_ERR_NOT_FOUND) << ex.what();
    }
    // A ref passed on as an argument is not bound: on(peer) binds it, without the lease.
    icp::Ref passed = icp::unpack<icp::Ref>(icp::pack(later));
    EXPECT_FALSE(passed.bound());
    EXPECT_THROW(passed.call<int>("Grab", 0), icp::error);
    EXPECT_EQ(passed.on(peer).call<int>("Grab", 0), 502);   // 500 + 0 + the second frame
    // A lease nothing releases: a raw reply is not turned into a ref. (A ref still alive here
    // would send its release just before the client closes, and may or may not get it out.)
    const icp::bytes kept = client.call_raw("Open", icp::pack(std::vector<int>{7}));
    EXPECT_EQ(count(), 2);
    later.release();
    EXPECT_TRUE(eventually([&] { return count() == 1; }));
  }   // destroying the client keeps its lease for the grace period (10 s)
  EXPECT_EQ(count(), 1);
  server.stop();   // frees what is left
  EXPECT_EQ(count(), 0);
  EXPECT_EQ(g_cameras_alive, 0);

  // An object outside a handler's result cannot be exported.
  EXPECT_THROW(icp::pack(icp::Object(std::make_shared<Camera>(0), camera)), icp::error);
}

TEST(Wrapper, Events) {
  icp::Server server("tcp://127.0.0.1:0");
  server.start(2);
  icp::Client client(server.endpoint());

  std::mutex mutex;
  std::condition_variable cv;
  std::vector<double> temps;
  std::vector<std::vector<int>> lists;
  std::uint64_t dropped_total = 0;
  auto wait_until = [&](auto done) {
    std::unique_lock lock(mutex);
    return cv.wait_for(lock, 5s, done);
  };

  icp::Subscription temp = client.subscribe<double>("temp", [&](double t) {
    std::lock_guard lock(mutex);
    temps.push_back(t);
    cv.notify_all();
  });
  auto list = client.subscribe<std::vector<int>>("list", [&](std::vector<int> v, std::uint64_t dropped) {
    std::lock_guard lock(mutex);
    lists.push_back(std::move(v));
    dropped_total += dropped;
    cv.notify_all();
  });
  EXPECT_TRUE(temp);
  EXPECT_EQ(temp.topic(), "temp");

  server.publish("temp", 21.5);
  server.publish("temp", std::string("not a number"));   // does not unpack as double: skipped
  server.publish("temp", 22.0);
  server.publish("list", std::vector<int>{1, 2, 3});
  ASSERT_TRUE(wait_until([&] { return temps.size() == 2 && lists.size() == 1; }));
  EXPECT_EQ(temps, (std::vector<double>{21.5, 22.0}));
  EXPECT_EQ(lists[0], (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(dropped_total, 0u);

  icp::Subscription moved = std::move(temp);   // moving keeps one subscription
  EXPECT_FALSE(temp);
  EXPECT_THROW(client.subscribe<double>("temp", [](double) {}), icp::error);   // already subscribed
  moved.reset();
  EXPECT_FALSE(moved);
  server.publish("temp", 99.0);
  server.publish("list", std::vector<int>{4});   // marker: after it, a "temp" event would have arrived
  ASSERT_TRUE(wait_until([&] { return lists.size() == 2; }));
  EXPECT_EQ(temps.size(), 2u);
  EXPECT_THROW(server.publish("", 1), icp::error);
}

TEST(Wrapper, PipeAccess) {
  icp::Server tcp("tcp://127.0.0.1:0");
  try {
    tcp.set_pipe_access("Users");
    FAIL() << "a tcp:// server took a pipe access";
  } catch (const icp::error& e) {
    EXPECT_EQ(e.status(), ICP_ERR_INVALID_ARG);
  }
#ifdef _WIN32
  const std::string endpoint = "pipe://IcpService.WrapperTests." + std::to_string(std::random_device{}());
  icp::Server server(endpoint);
  server.set_pipe_access("BUILTIN\\Users");
  server.on("Add", [](int a, int b) { return a + b; });
  server.start(1);
  icp::Client client(endpoint);
  EXPECT_EQ(client.call<int>("Add", 2, 3), 5);
#endif
}

// Phase 5, task 1: icp::Tls, Server::set_tls, Client with a certificate, set_tls.
TEST(Wrapper, Tls) {
  const std::string pki = ICP_TEST_PKI;
  if (!std::ifstream(pki + "/ca.pem")) GTEST_SKIP() << "no test certificates in " << pki;
  auto tls = [&](const std::string& name) { return icp::Tls{pki + "/ca.pem", pki + "/" + name + ".pem", pki + "/" + name + ".key"}; };

  icp::Server server("tls://127.0.0.1:0");
  icp::Tls server_tls = tls("server");
  server_tls.peers = "pc-a";
  server.set_tls(server_tls);
  server.on("Add", [](int a, int b) { return a + b; });
  server.start(1);
  const std::string endpoint = server.endpoint();

  icp::Client client(endpoint, tls("pc-a"));
  EXPECT_EQ(client.call<int>("Add", 2, 3), 5);
  try {
    icp::Client refused(endpoint, tls("pc-b"));
    FAIL() << "pc-b is not on the allowlist";
  } catch (const icp::error& e) {
    EXPECT_EQ(e.status(), ICP_ERR_AUTH);
  }
  icp::set_tls(tls("pc-a"));
  EXPECT_EQ(icp::call<int>(endpoint, "Add", 20, 22), 42);
  icp::clear_tls();
}

// Phase 5, task 2: CallChain::caller/origin, Server::allow, icp::allow, set_require_tls.
TEST(Wrapper, CallerAndPermissions) {
  const std::string pki = ICP_TEST_PKI;
  if (!std::ifstream(pki + "/ca.pem")) GTEST_SKIP() << "no test certificates in " << pki;
  auto tls = [&](const std::string& name) { return icp::Tls{pki + "/ca.pem", pki + "/" + name + ".pem", pki + "/" + name + ".key"}; };

  icp::Server server("tls://127.0.0.1:0");
  server.set_tls(tls("server"));
  server.on("Whoami", [] {
    const auto chain = icp::CallChain::current();
    return chain.caller() + "|" + chain.origin();
  });
  server.on("Move", [](int x) { return x; });
  server.allow("Move", "pc-a");
  server.start(1);
  const std::string endpoint = server.endpoint();

  icp::Client a(endpoint, tls("pc-a"));
  icp::Client b(endpoint, tls("pc-b"));
  EXPECT_EQ(a.call<std::string>("Whoami"), "pc-a|pc-a");
  EXPECT_EQ(b.call<std::string>("Whoami"), "pc-b|pc-b");
  EXPECT_EQ(a.call<int>("Move", 7), 7);
  try {
    b.call<int>("Move", 7);
    FAIL() << "pc-b may not call Move";
  } catch (const icp::error& e) {
    EXPECT_EQ(e.status(), ICP_ERR_AUTH);
    EXPECT_NE(std::string(e.what()).find("may not call 'Move'"), std::string::npos) << e.what();
  }
  server.allow("Move", std::nullopt);
  EXPECT_EQ(b.call<int>("Move", 8), 8);

  EXPECT_THROW(icp::allow("Mo*ve", "pc-a"), icp::error);
  icp::set_require_tls(true);
  EXPECT_THROW(icp::Client("tcp://192.0.2.1:9"), icp::error);
  icp::set_require_tls(false);
}
