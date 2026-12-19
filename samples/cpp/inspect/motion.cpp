// inspect_motion - process D of the Inspect demo (samples/inspect.md): the C++ motion
// service, last in the chain A (C# UI) -> B (C# service) -> C (Python AI) -> D.
//
//   inspect_motion [endpoint]          default tcp://127.0.0.1:0
//
// Prints "listening on <endpoint>" once it accepts calls; stops when its input closes.
//
//   int MarkDefects(defects)   marks the defects on the board; returns how many. A defect of
//                              kind "slow" makes the move take 5 s: the handler watches its
//                              call chain and stops when it is cancelled (deadline, caller).
//   Ref OpenAxis()             a remote object (task 6): MoveTo(mm) and Position()
//   int Ping()                 for the one-hop latency
//   map LastChain()            what, trace, hop and whether the last MarkDefects saw a cancel
//   int Objects()              objects the server holds (leak check)

#include <icp.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

// One defect found by the AI. A map on the wire ({"x": .., "y": .., "kind": .., "score": ..}),
// the same in every language of the demo.
struct Defect {
  double x = 0;
  double y = 0;
  std::string kind;
  double score = 0;
  MSGPACK_DEFINE_MAP(x, y, kind, score);
};

// What the last MarkDefects saw of its call chain.
struct ChainSeen {
  std::string what;   // "slow" for a slow move, else "marked"
  std::string trace;
  int hop = -1;
  bool cancelled = false;
  MSGPACK_DEFINE_MAP(what, trace, hop, cancelled);
};

std::mutex g_mutex;
ChainSeen g_last;

void remember(const icp::CallChain& chain, const char* what, bool cancelled) {
  std::lock_guard lock(g_mutex);
  g_last = {what, chain ? chain.trace() : "", chain ? chain.hop() : -1, cancelled};
}

// The marking axis, exported to callers as a remote object.
struct Axis {
  std::atomic<double> position{0};
  double move_to(double mm) {
    if (mm < 0 || mm > 300) throw std::invalid_argument("position " + std::to_string(mm) + " mm is outside 0-300");
    position = mm;
    return mm;
  }
};

}  // namespace

int main(int argc, char** argv) {
  const std::string endpoint = argc > 1 ? argv[1] : "tcp://127.0.0.1:0";
  try {
    icp::Server server(endpoint);

    server.on("MarkDefects", [](std::vector<Defect> defects) {
      const auto chain = icp::CallChain::current();
      bool slow = false;
      for (const auto& d : defects) slow = slow || d.kind == "slow";
      if (slow) {   // a long move: stop as soon as the chain is cancelled
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!chain.cancelled() && std::chrono::steady_clock::now() < until)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        if (chain.cancelled()) {
          remember(chain, "slow", true);
          throw std::runtime_error("move stopped: cancelled");
        }
      }
      remember(chain, slow ? "slow" : "marked", false);
      return static_cast<int>(defects.size());
    });

    const auto axis = icp::Class<Axis>()
                          .on("MoveTo", &Axis::move_to)
                          .on("Position", [](Axis& a) { return a.position.load(); });
    server.on("OpenAxis", [&axis] { return icp::Object(std::make_shared<Axis>(), axis); });
    server.on("Ping", [] { return 0; });
    server.on("LastChain", [] {
      std::lock_guard lock(g_mutex);
      return g_last;
    });
    server.on("Objects", [&server] { return icp_server_object_count(server.handle()); });

    server.start(4);
    std::printf("listening on %s\n", server.endpoint().c_str());
    std::fflush(stdout);

    std::string line;
    std::getline(std::cin, line);   // Enter or end of input stops the server
    server.stop();
    return 0;
  } catch (const icp::error& ex) {
    std::fprintf(stderr, "inspect_motion: %s (status %d)\n", ex.what(), ex.status());
    return 1;
  }
}
