// Package check: a server, a call and an event through the installed C++ package.
#include <icp.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>

int main() {
  try {
    icp::Server server("tcp://127.0.0.1:0");
    server.on("Add", [](int a, int b) { return a + b; });
    server.start(1);

    icp::Client client(server.endpoint());
    if (client.call<int>("Add", 2, 3) != 5) {
      std::puts("package check: wrong sum");
      return 1;
    }

    std::mutex mutex;
    std::condition_variable cv;
    double temp = 0;
    auto sub = client.subscribe<double>("temp", [&](double t) {
      std::lock_guard lock(mutex);
      temp = t;
      cv.notify_all();
    });
    server.publish("temp", 21.5);
    std::unique_lock lock(mutex);
    if (!cv.wait_for(lock, std::chrono::seconds(5), [&] { return temp == 21.5; })) {
      std::puts("package check: no event");
      return 1;
    }
    std::printf("package check: ok (%s)\n", icp_version());
    return 0;
  } catch (const std::exception& e) {
    std::printf("package check: %s\n", e.what());
    return 1;
  }
}
