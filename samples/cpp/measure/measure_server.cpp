// measure_server - serves the device methods until its input is closed or Enter is pressed.
//
//   measure_server [endpoint]          default tcp://127.0.0.1:5555
//
// Prints "listening on <endpoint>" once it accepts calls (with the actual port when the
// endpoint ends in ":0").

#include "device_api.hpp"

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

int main(int argc, char** argv) {
  const std::string endpoint = argc > 1 ? argv[1] : "tcp://127.0.0.1:5555";
  try {
    // Typed methods: in/out and out parameters arrive as references.
    icp::serve(device::Measure, [](int channel, double& gain, std::string& unit) {
      if (channel < 0 || channel > 7) throw std::invalid_argument("no channel " + std::to_string(channel));
      gain = std::clamp(gain, 1.0, 8.0);   // the device supports gains 1 to 8
      unit = "mV";
      return static_cast<int>(100 * channel * gain);
    });

    icp::serve(device::MoveTo, [](double target, double speed) {
      if (speed <= 0) return MoveResult{1, 0.0};
      return MoveResult{0, target};
    });

    // A plain function: arguments and result as MessagePack values, no definition needed.
    icp::serve("Add", [](int a, int b) { return a + b; });

    icp::listen(endpoint);
    std::printf("listening on %s\n", icp::listen_endpoint().c_str());
    std::fflush(stdout);

    std::string line;
    std::getline(std::cin, line);   // Enter or end of input stops the server
    icp::shutdown();
    return 0;
  } catch (const icp::error& ex) {
    std::fprintf(stderr, "measure_server: %s (status %d)\n", ex.what(), ex.status());
    return 1;
  }
}
