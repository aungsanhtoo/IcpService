// io_runtime.cpp - see io_runtime.hpp.

#include "io_runtime.hpp"

#include <algorithm>
#include <mutex>

namespace icp::transport {

IoRuntime::IoRuntime(int threads) : work_(asio::make_work_guard(io_)) {
  threads_.reserve(static_cast<std::size_t>(std::max(threads, 1)));
  for (int i = 0; i < std::max(threads, 1); ++i) threads_.emplace_back([this] { io_.run(); });
}

IoRuntime::~IoRuntime() {
  work_.reset();
  io_.stop();
  for (auto& t : threads_) {
    if (t.get_id() == std::this_thread::get_id())
      t.detach();   // only possible without create(); create() avoids this case
    else if (t.joinable())
      t.join();
  }
}

bool IoRuntime::in_io_thread() const {
  const auto self = std::this_thread::get_id();
  return std::any_of(threads_.begin(), threads_.end(),
                     [self](const std::thread& t) { return t.get_id() == self; });
}

std::shared_ptr<IoRuntime> IoRuntime::create(int threads) {
  return std::shared_ptr<IoRuntime>(new IoRuntime(threads), [](IoRuntime* runtime) {
    if (runtime->in_io_thread())
      std::thread([runtime] { delete runtime; }).detach();
    else
      delete runtime;
  });
}

std::shared_ptr<IoRuntime> IoRuntime::shared() {
  static std::mutex mutex;
  static std::weak_ptr<IoRuntime> current;
  std::lock_guard lock(mutex);
  auto runtime = current.lock();
  if (!runtime) {
    runtime = create(2);
    current = runtime;
  }
  return runtime;
}

}  // namespace icp::transport
