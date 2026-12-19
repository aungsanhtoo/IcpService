// The C++ examples of the user guide (docs/guide). ctest builds and runs this program; every
// region between [example:name] and [/example] is shown in the guide (tools/doc_examples.py
// checks that the guide shows exactly this code). Each part checks its own result.

#include <icp.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

std::string g_endpoint;

int failures = 0;
void expect(bool ok, const char* what) {
  if (!ok) {
    std::printf("FAILED: %s\n", what);
    ++failures;
  }
}

void getting_started() {
  // [example:getting-started]
  icp::serve("Add", [](int a, int b) { return a + b; });   // a plain function

  icp::listen("tcp://127.0.0.1:0");                          // port 0: any free port
  const std::string endpoint = icp::listen_endpoint();       // e.g. tcp://127.0.0.1:50123
  std::cout << icp::call<int>(endpoint, "Add", 2, 3) << "\n";   // 5
  // [/example]
  expect(icp::call<int>(endpoint, "Add", 2, 3) == 5, "Add");
  g_endpoint = endpoint;
}

// [example:typed-definition]
// int Measure(int channel, ref double gain, out string unit), shared by caller and server
const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> Measure{
    "Measure", 1, {"channel", "gain", "unit"}};
// [/example]

void typed_methods() {
  const std::string& endpoint = g_endpoint;
  // [example:typed]
  icp::serve(Measure, [](int channel, double& gain, std::string& unit) {
    gain *= 2;      // in/out: the caller sees the new value
    unit = "mV";    // out
    return 100 * channel;
  });

  double gain = 1.5;
  std::string unit;
  const int value = Measure.call(endpoint, 1, gain, unit);   // 100, gain 3.0, unit "mV"
  // [/example]
  expect(value == 100 && gain == 3.0 && unit == "mV", "Measure");
}

void errors() {
  const std::string& endpoint = g_endpoint;
  // [example:errors]
  icp::serve("Divide", [](int a, int b) {
    if (b == 0) throw std::invalid_argument("division by zero");
    return a / b;
  });

  try {
    icp::call<int>(endpoint, "Divide", 1, 0);
  } catch (const icp::remote_error& e) {   // the handler threw: its text arrives
    std::cout << "remote: " << e.what() << "\n";   // remote: division by zero
  } catch (const icp::error& e) {          // anything else: e.status() says what
    std::cout << "status " << e.status() << "\n";
  }
  // [/example]
  try {
    icp::call<int>(endpoint, "NoSuchMethod");
    expect(false, "NoSuchMethod");
  } catch (const icp::error& e) {
    expect(e.status() == ICP_ERR_NOT_FOUND, "NOT_FOUND");
  }
}

void async_calls() {
  const std::string& endpoint = g_endpoint;
  // [example:async]
  std::future<int> sum = icp::call_async<int>(endpoint, "Add", 2, 3);
  std::cout << sum.get() << "\n";   // 5

  // An asynchronous handler answers later, from any thread; the worker is free meanwhile.
  icp::serve_async("AddLater", [](icp::Respond<int> respond, int a, int b) {
    std::thread([respond, a, b] { respond(a + b); }).detach();
  });
  std::cout << icp::call<int>(endpoint, "AddLater", 4, 5) << "\n";   // 9
  // [/example]
  expect(icp::call<int>(endpoint, "AddLater", 4, 5) == 9, "AddLater");
}

void events() {
  // [example:events]
  icp::Server server("tcp://127.0.0.1:0");
  server.start();
  icp::Client client(server.endpoint());

  std::mutex mutex;
  std::condition_variable cv;
  std::vector<double> temps;
  icp::Subscription sub = client.subscribe<double>("temp", [&](double t, std::uint64_t dropped) {
    std::lock_guard lock(mutex);   // runs on the client's event thread
    if (dropped > 0) std::cout << dropped << " readings lost\n";   // a slow subscriber
    temps.push_back(t);
    cv.notify_all();
  });

  server.publish("temp", 21.5);    // to every subscriber; never waits
  std::unique_lock lock(mutex);
  cv.wait_for(lock, std::chrono::seconds(5), [&] { return !temps.empty(); });
  // destroying 'sub' (or sub.reset()) unsubscribes
  // [/example]
  expect(temps.size() == 1 && temps[0] == 21.5, "event");
}

// [example:objects-class]
struct Camera {
  int index;
  int frames = 0;
  int grab(int exposure_ms) { return index * 1000 + exposure_ms + ++frames; }
};
// [/example]

void remote_objects() {
  const std::string& endpoint = g_endpoint;
  // [example:objects]
  static const auto camera = icp::Class<Camera>().on("Grab", &Camera::grab);
  icp::serve("OpenCamera", [](int index) {
    return icp::Object(std::make_shared<Camera>(Camera{index}), camera);   // stays in the server
  });

  icp::Ref cam = icp::call<icp::Ref>(endpoint, "OpenCamera", 2);
  std::cout << cam.call<int>("Grab", 20) << "\n";   // 2021
  // the last copy of 'cam' releases the camera in the server
  // [/example]
  expect(cam.call<int>("Grab", 20) == 2022, "Grab");
}

void call_chains() {
  const std::string& endpoint = g_endpoint;
  // [example:chains]
  icp::serve("Hop", [] { return icp::CallChain::current().hop(); });   // 0, 1, 2 ...
  icp::serve("Outer", [endpoint] {
    return icp::call<int>(endpoint, "Hop");   // continues the chain: same trace, one hop deeper
  });
  std::cout << icp::call<int>(endpoint, "Outer") << "\n";   // 1

  icp::serve("Slow", [] {
    const auto chain = icp::CallChain::current();
    while (!chain.cancelled())   // deadline, the caller's cancel or a lost connection
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    throw std::runtime_error("stopped");
  });
  try {
    icp::proxy(endpoint, 200).call<int>("Slow");   // a 200 ms timeout: the deadline travels along
  } catch (const icp::error& e) {
    std::cout << (e.status() == ICP_ERR_TIMEOUT ? "timeout" : e.what()) << "\n";   // timeout
  }
  // [/example]
  expect(icp::call<int>(endpoint, "Outer") == 1, "Outer");
}

void security() {
  // [example:token]
  icp::Server server("tcp://127.0.0.1:0", "s3cret");   // every client must present the token
  server.on("Add", [](int a, int b) { return a + b; });
  server.start();
  icp::Client client(server.endpoint(), "s3cret");
  std::cout << client.call<int>("Add", 1, 2) << "\n";   // 3
  // [/example]
  try {
    icp::Client wrong(server.endpoint(), "wrong");
    expect(false, "wrong token");
  } catch (const icp::error& e) {
    expect(e.status() == ICP_ERR_AUTH, "AUTH");
  }
}

}  // namespace

int main() {
  try {
    getting_started();
    typed_methods();
    errors();
    async_calls();
    events();
    remote_objects();
    call_chains();
    security();
  } catch (const std::exception& e) {
    std::printf("FAILED: %s\n", e.what());
    return 1;
  }
  icp_shutdown();
  if (failures) return 1;
  std::printf("guide examples: ok\n");
  return 0;
}
