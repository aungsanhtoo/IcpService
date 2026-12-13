// eCAL evaluation, C++ side.
//   ecal_eval_cpp server <service>
//   ecal_eval_cpp client <service> [iterations]
//   ecal_eval_cpp layout              (sizes of the C structs the C# P/Invoke code mirrors)
// Arguments travel as msgpack: request [channel, gain], response [code, newGain, unit].

#include <ecal/ecal.h>
#include <ecal_c/service/types.h>
#include <msgpack.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace {

const eCAL::SServiceMethodInformation kMeasure{"measure", {}, {}};

int runServer(const std::string& service) {
  eCAL::CServiceServer server(service);
  server.SetMethodCallback(kMeasure, [](const eCAL::SServiceMethodInformation&, const std::string& request,
                                        std::string& response) -> int {
    const auto args = msgpack::unpack(request.data(), request.size()).get().as<std::tuple<int, double>>();
    msgpack::sbuffer out;
    msgpack::pack(out, std::make_tuple(0, std::get<1>(args) * 1.1, std::string("mV")));
    response.assign(out.data(), out.size());
    return 0;
  });
  std::cout << "READY cpp " << service << std::endl;
  while (eCAL::Ok()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
  return 0;
}

std::tuple<int, double, std::string> call(const eCAL::CServiceClient& client) {
  msgpack::sbuffer request;
  msgpack::pack(request, std::make_tuple(1, 2.0));
  eCAL::ServiceResponseVecT responses;
  if (!client.CallWithResponse("measure", std::string(request.data(), request.size()), responses, 2000) ||
      responses.empty() || responses[0].call_state != eCAL::eCallState::executed)
    throw std::runtime_error("call failed");
  const auto& r = responses[0].response;
  return msgpack::unpack(r.data(), r.size()).get().as<std::tuple<int, double, std::string>>();
}

int runClient(const std::string& service, int iterations) {
  eCAL::CServiceClient client(service, {kMeasure});
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (!client.IsConnected()) {
    if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("no server for service " + service);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  const auto [code, newGain, unit] = call(client);
  const bool ok = code == 0 && std::abs(newGain - 2.2) < 1e-9 && unit == "mV";

  std::vector<double> us;
  us.reserve(iterations);
  for (int i = 0; i < iterations; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    call(client);
    us.push_back(std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count());
  }
  std::sort(us.begin(), us.end());
  const auto pct = [&](double p) { return us.empty() ? 0.0 : us[static_cast<size_t>(p * (us.size() - 1))]; };
  std::cout << "RESULT lang=cpp ok=" << ok << " p50_us=" << pct(0.50) << " p99_us=" << pct(0.99) << std::endl;
  return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char* argv[]) {
  if (argc == 2 && std::string(argv[1]) == "layout") {
    std::cout << "LAYOUT method_info=" << sizeof(eCAL_SServiceMethodInformation)
              << " response=" << sizeof(eCAL_SServiceResponse) << std::endl;
    return 0;
  }
  if (argc < 3) {
    std::cerr << "usage: ecal_eval_cpp server|client <service> [iterations]\n";
    return 2;
  }
  const std::string mode = argv[1], service = argv[2];
  const int iterations = argc > 3 ? std::stoi(argv[3]) : 2000;
  eCAL::Initialize("ecal_eval_cpp_" + mode);
  int rc = 1;
  try {
    rc = mode == "server" ? runServer(service) : runClient(service, iterations);
  } catch (const std::exception& ex) {
    std::cerr << "ERROR cpp: " << ex.what() << std::endl;
  }
  eCAL::Finalize();
  return rc;
}
