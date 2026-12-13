// gRPC evaluation, C++ side.
//   grpc_eval_cpp server <port>
//   grpc_eval_cpp client <port> [iterations]

#include "device.grpc.pb.h"

#include <grpcpp/grpcpp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

class DeviceImpl final : public eval::Device::Service {
  grpc::Status Measure(grpc::ServerContext*, const eval::MeasureRequest* request,
                       eval::MeasureReply* reply) override {
    reply->set_code(0);
    reply->set_gain(request->gain() * 1.1);
    reply->set_unit("mV");
    return grpc::Status::OK;
  }
};

int runServer(const std::string& port) {
  DeviceImpl service;
  grpc::ServerBuilder builder;
  builder.AddListeningPort("127.0.0.1:" + port, grpc::InsecureServerCredentials());
  builder.RegisterService(&service);
  const auto server = builder.BuildAndStart();
  if (!server) throw std::runtime_error("cannot listen on port " + port);
  std::cout << "READY cpp " << port << std::endl;
  server->Wait();
  return 0;
}

// The thin wrapper: gives the generated stub the ref/out signature of the test case.
class DeviceClient {
 public:
  explicit DeviceClient(std::shared_ptr<grpc::Channel> channel) : stub_(eval::Device::NewStub(channel)) {}

  int Measure(int channel, double& gain, std::string& unit) {
    eval::MeasureRequest request;
    request.set_channel(channel);
    request.set_gain(gain);
    eval::MeasureReply reply;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(2));
    const auto status = stub_->Measure(&context, request, &reply);
    if (!status.ok()) throw std::runtime_error("call failed: " + status.error_message());
    gain = reply.gain();
    unit = reply.unit();
    return reply.code();
  }

 private:
  std::unique_ptr<eval::Device::Stub> stub_;
};

int runClient(const std::string& port, int iterations) {
  const auto channel = grpc::CreateChannel("127.0.0.1:" + port, grpc::InsecureChannelCredentials());
  if (!channel->WaitForConnected(std::chrono::system_clock::now() + std::chrono::seconds(15)))
    throw std::runtime_error("no server on port " + port);
  DeviceClient device(channel);

  double gain = 2.0;
  std::string unit;
  const int code = device.Measure(1, gain, unit);
  const bool ok = code == 0 && std::abs(gain - 2.2) < 1e-9 && unit == "mV";

  std::vector<double> us;
  us.reserve(iterations);
  for (int i = 0; i < iterations; ++i) {
    double g = 2.0;
    std::string u;
    const auto t0 = std::chrono::steady_clock::now();
    device.Measure(1, g, u);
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
    std::cerr << "usage: grpc_eval_cpp server|client <port> [iterations]\n";
    return 2;
  }
  const std::string mode = argv[1], port = argv[2];
  const int iterations = argc > 3 ? std::stoi(argv[3]) : 2000;
  try {
    return mode == "server" ? runServer(port) : runClient(port, iterations);
  } catch (const std::exception& ex) {
    std::cerr << "ERROR cpp: " << ex.what() << std::endl;
    return 1;
  }
}
