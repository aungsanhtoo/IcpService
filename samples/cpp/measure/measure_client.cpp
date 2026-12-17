// measure_client - calls the device methods of measure_server.
//
//   measure_client [--bench N] [endpoint]          default tcp://127.0.0.1:5555
//
// Exit code 0 if every call behaved as expected. --bench N then times N typed Measure calls
// through the generated proxy and prints "bench: Measure p50 <us> us p99 <us> us (N calls)".

#include "device.icp.hpp"   // generated from idl/device.toml

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

int failures = 0;

void expect(bool ok, const char* what) {
  std::printf("  %-48s %s\n", what, ok ? "ok" : "FAILED");
  if (!ok) ++failures;
}

// Times 'calls' typed calls after a warm-up and prints the median and the 99th percentile.
void bench(device::DeviceProxy& proxy, int calls) {
  using clock = std::chrono::steady_clock;
  double gain = 2.0;
  std::string unit;
  for (int i = 0; i < 200; ++i) proxy.Measure(1, gain, unit);
  std::vector<double> us(static_cast<std::size_t>(calls));
  for (auto& t : us) {
    const auto start = clock::now();
    proxy.Measure(1, gain, unit);
    t = std::chrono::duration<double, std::micro>(clock::now() - start).count();
  }
  std::sort(us.begin(), us.end());
  std::printf("bench: Measure p50 %.1f us p99 %.1f us (%d calls)\n", us[us.size() / 2], us[us.size() * 99 / 100],
              calls);
}

}  // namespace

int main(int argc, char** argv) {
  int bench_calls = 0;
  std::string peer = "tcp://127.0.0.1:5555";
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--bench" && i + 1 < argc) {
      bench_calls = std::max(1, std::atoi(argv[++i]));
    } else {
      peer = arg;
    }
  }
  try {
    std::printf("calling %s\n", peer.c_str());

    // 1. One-line call of a plain function.
    const int sum = icp::call<int>(peer, "Add", 2, 3);
    std::printf("Add(2, 3) = %d\n", sum);
    expect(sum == 5, "plain call");

    // 2. Typed call with in/out and out parameters: gain and unit are written back.
    double gain = 12.0;   // more than the device supports
    std::string unit;
    const int value = device::Measure.call(peer, 3, gain, unit);
    std::printf("Measure(3, gain) = %d %s, gain used %.1f\n", value, unit.c_str(), gain);
    expect(value == 2400 && unit == "mV" && gain == 8.0, "in/out and out parameters");

    // 3. A struct as result.
    const device::MoveResult move = device::MoveTo.call(peer, 12.5, 100.0);
    std::printf("MoveTo(12.5, 100) = code %d, position %.1f\n", move.code, move.position);
    expect(move.code == 0 && move.position == 12.5, "struct result");

    // 4. An error in the handler arrives as icp::remote_error; arguments stay unchanged.
    gain = 2.0;
    try {
      device::Measure.call(peer, 42, gain, unit);
      expect(false, "remote error");
    } catch (const icp::remote_error& ex) {
      std::printf("Measure(42, gain) failed: %s\n", ex.what());
      expect(gain == 2.0, "remote error, arguments unchanged");
    }

    // 5. A proxy keeps the peer and the timeout.
    const auto dev = icp::proxy(peer, 1000);
    expect(dev.call<int>("Add", 40, 2) == 42, "proxy");

    // 6. The generated typed proxy: every method of the service, bound to the peer.
    device::DeviceProxy proxy(peer);
    gain = 4.0;
    expect(proxy.Measure(1, gain, unit) == 400 && proxy.MoveTo(1.0, 1.0).code == 0, "generated typed proxy");

    if (bench_calls > 0 && failures == 0) bench(proxy, bench_calls);
  } catch (const icp::error& ex) {
    std::fprintf(stderr, "measure_client: %s (status %d)\n", ex.what(), ex.status());
    return 1;
  }
  std::printf(failures ? "%d check(s) failed\n" : "all checks passed\n", failures);
  return failures ? 1 : 0;
}
