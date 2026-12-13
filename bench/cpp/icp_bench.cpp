// icp_bench - IcpService benchmark, C++ side (the M0 harness test case, report Section 22.5).
//
//   icp_bench server <endpoint> [workers]
//   icp_bench client <endpoint> [iterations]
//   icp_bench throughput <endpoint> <threads> <seconds>
//
// The method is the typed Measure of the M0 evaluation: int Measure(int channel,
// ref double gain, out string unit). The server returns 0, gain * 1.1 and "mV"; the client
// checks Measure(1, 2.0) == (0, 2.2, "mV"), then times single calls and prints
//   RESULT lang=cpp ok=1 p50_us=.. p99_us=..
// The same line format as the Ice, eCAL and gRPC programs in eval/.

#include "icp.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)> Measure{
    "Measure", 1, {"channel", "gain", "unit"}};

int run_server(const std::string& endpoint, int workers) {
  icp::Server server(endpoint);
  server.on(Measure, [](int, double& gain, std::string& unit) {
    gain *= 1.1;
    unit = "mV";
    return 0;
  });
  server.start(workers);
  std::cout << "READY cpp " << server.endpoint() << std::endl;
  for (;;) std::this_thread::sleep_for(std::chrono::hours(1));   // stopped by the runner
}

// Connects, retrying until the server is up (15 s at most), like the M0 clients.
icp::Client connect(const std::string& endpoint) {
  const auto deadline = Clock::now() + std::chrono::seconds(15);
  for (;;) {
    try {
      return icp::Client(endpoint, {}, 2000);
    } catch (const icp::error&) {
      if (Clock::now() > deadline) throw;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }
}

bool call_ok(const icp::Client& client) {
  double gain = 2.0;
  std::string unit;
  const int code = Measure.call(client, 1, gain, unit);
  return code == 0 && std::abs(gain - 2.2) < 1e-9 && unit == "mV";
}

double pct(const std::vector<double>& sorted, double p) {
  return sorted.empty() ? 0.0 : sorted[static_cast<std::size_t>(p * static_cast<double>(sorted.size() - 1))];
}

int run_client(const std::string& endpoint, int iterations) {
  const icp::Client client = connect(endpoint);
  const bool ok = call_ok(client);
  std::vector<double> us;
  us.reserve(static_cast<std::size_t>(iterations));
  for (int i = 0; i < iterations; ++i) {
    const auto t0 = Clock::now();
    call_ok(client);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
  }
  std::sort(us.begin(), us.end());
  std::printf("RESULT lang=cpp ok=%d p50_us=%.1f p99_us=%.1f\n", ok ? 1 : 0, pct(us, 0.50), pct(us, 0.99));
  return ok ? 0 : 1;
}

// Several threads call through one shared connection for a fixed time.
int run_throughput(const std::string& endpoint, int threads, int seconds) {
  const icp::Client client = connect(endpoint);
  if (!call_ok(client)) return 1;
  std::atomic<bool> stop{false};
  std::atomic<long long> failures{0};
  std::vector<std::vector<double>> per_thread(static_cast<std::size_t>(threads));
  std::vector<std::thread> pool;
  const auto start = Clock::now();
  for (int t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      auto& us = per_thread[static_cast<std::size_t>(t)];
      while (!stop) {
        const auto t0 = Clock::now();
        try {
          if (!call_ok(client)) ++failures;
        } catch (const icp::error&) {
          ++failures;
        }
        us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
      }
    });
  }
  std::this_thread::sleep_for(std::chrono::seconds(seconds));
  stop = true;
  for (auto& th : pool) th.join();
  const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();

  std::vector<double> all;
  for (const auto& v : per_thread) all.insert(all.end(), v.begin(), v.end());
  std::sort(all.begin(), all.end());
  std::printf("THROUGHPUT lang=cpp threads=%d calls=%zu failures=%lld calls_per_s=%.0f p50_us=%.1f p99_us=%.1f\n",
              threads, all.size(), failures.load(), static_cast<double>(all.size()) / elapsed, pct(all, 0.50),
              pct(all, 0.99));
  return failures == 0 ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    std::cerr << "usage: icp_bench server <endpoint> [workers]\n"
                 "       icp_bench client <endpoint> [iterations]\n"
                 "       icp_bench throughput <endpoint> <threads> <seconds>\n";
    return 2;
  }
  const std::string mode = argv[1], endpoint = argv[2];
  try {
    if (mode == "server") return run_server(endpoint, argc > 3 ? std::stoi(argv[3]) : 0);
    if (mode == "client") return run_client(endpoint, argc > 3 ? std::stoi(argv[3]) : 2000);
    if (mode == "throughput" && argc > 4) return run_throughput(endpoint, std::stoi(argv[3]), std::stoi(argv[4]));
    std::cerr << "unknown mode '" << mode << "'\n";
    return 2;
  } catch (const std::exception& ex) {
    std::cerr << "ERROR cpp: " << ex.what() << std::endl;
    return 1;
  }
}
