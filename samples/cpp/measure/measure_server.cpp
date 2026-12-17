// measure_server - serves the device methods until its input is closed or Enter is pressed.
//
//   measure_server [endpoint]          default tcp://127.0.0.1:5555
//
// Prints "listening on <endpoint>" once it accepts calls (with the actual port when the
// endpoint ends in ":0").

#include "device.icp.hpp"   // generated from idl/device.toml

#include <algorithm>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

// The device: implements the generated service class. In/out and out parameters arrive
// as references.
class Device final : public device::DeviceService {
 public:
  std::int32_t Measure(std::int32_t channel, double& gain, std::string& unit) override {
    if (channel < 0 || channel > 7) throw std::invalid_argument("no channel " + std::to_string(channel));
    gain = std::clamp(gain, 1.0, 8.0);   // the device supports gains 1 to 8
    unit = "mV";
    return static_cast<std::int32_t>(100 * channel * gain);
  }

  device::MoveResult MoveTo(double target, double speed) override {
    if (speed <= 0) return {1, 0.0};
    return {0, target};
  }
};

}  // namespace

int main(int argc, char** argv) {
  const std::string endpoint = argc > 1 ? argv[1] : "tcp://127.0.0.1:5555";
  try {
    static Device dev;   // served by the default server: lives as long as the process
    device::serve(dev);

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
