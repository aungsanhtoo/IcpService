// io_runtime.hpp - the Asio io_context and its I/O threads.
//
// One runtime is shared by all servers and clients of the process. It is reference
// counted: created by the first user, stopped and joined when the last user releases
// it. Threads are therefore never joined while the DLL is being unloaded, which would
// deadlock on Windows (loader lock).
#pragma once

#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>

#include <memory>
#include <thread>
#include <vector>

namespace icp::transport {

class IoRuntime {
 public:
  explicit IoRuntime(int threads);
  ~IoRuntime();

  IoRuntime(const IoRuntime&) = delete;
  IoRuntime& operator=(const IoRuntime&) = delete;

  asio::io_context& context() { return io_; }

  // True if the calling thread is one of this runtime's I/O threads.
  bool in_io_thread() const;

  // Creates a runtime whose last release is safe from any thread: if the last
  // reference is dropped on one of its own I/O threads, a helper thread stops and
  // joins it, because a thread cannot tear down the io_context it is running in.
  static std::shared_ptr<IoRuntime> create(int threads);

  // The process-wide runtime (2 I/O threads), created on first use.
  static std::shared_ptr<IoRuntime> shared();

 private:
  asio::io_context io_;
  asio::executor_work_guard<asio::io_context::executor_type> work_;
  std::vector<std::thread> threads_;
};

}  // namespace icp::transport
