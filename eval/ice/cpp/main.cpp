// Ice evaluation, C++ side.
//   ice_eval_cpp server <port>
//   ice_eval_cpp client <port> [iterations]
// The client checks the result and prints one line:
//   RESULT lang=cpp ok=1 p50_us=.. p99_us=..

#include "Device.h"

#include <Ice/Ice.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

class DeviceI final : public Eval::Device {
public:
  int measure(int /*channel*/, double gain, double& newGain, std::string& unit,
              const Ice::Current&) override {
    newGain = gain * 1.1;
    unit = "mV";
    return 0;
  }
};

int runServer(const Ice::CommunicatorPtr& communicator, const std::string& port) {
  auto adapter = communicator->createObjectAdapterWithEndpoints("Device", "tcp -h 127.0.0.1 -p " + port);
  adapter->add(std::make_shared<DeviceI>(), Ice::stringToIdentity("device"));
  adapter->activate();
  std::cout << "READY cpp " << port << std::endl;
  communicator->waitForShutdown();
  return 0;
}

int runClient(const Ice::CommunicatorPtr& communicator, const std::string& port, int iterations) {
  Eval::DevicePrx device{communicator, "device:tcp -h 127.0.0.1 -p " + port};

  double newGain = 0;
  std::string unit;
  const int code = device->measure(1, 2.0, newGain, unit);
  const bool ok = code == 0 && std::abs(newGain - 2.2) < 1e-9 && unit == "mV";

  std::vector<double> us;
  us.reserve(iterations);
  for (int i = 0; i < iterations; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    device->measure(1, 2.0, newGain, unit);
    us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(us.begin(), us.end());
  const auto pct = [&](double p) { return us.empty() ? 0.0 : us[static_cast<size_t>(p * (us.size() - 1))]; };
  std::cout << "RESULT lang=cpp ok=" << ok << " p50_us=" << pct(0.50) << " p99_us=" << pct(0.99) << std::endl;
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc < 3) {
    std::cerr << "usage: ice_eval_cpp server|client <port> [iterations]\n";
    return 2;
  }
  try {
    const std::string mode = argv[1], port = argv[2];
    const int iterations = argc > 3 ? std::stoi(argv[3]) : 2000;
    Ice::CommunicatorHolder holder{Ice::initialize()};
    return mode == "server" ? runServer(holder.communicator(), port)
                            : runClient(holder.communicator(), port, iterations);
  } catch (const std::exception& ex) {
    std::cerr << "ERROR cpp: " << ex.what() << std::endl;
    return 1;
  }
}
