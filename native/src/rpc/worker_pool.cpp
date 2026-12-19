// worker_pool.cpp - see worker_pool.hpp.

#include "rpc/worker_pool.hpp"

#include <algorithm>
#include <stdexcept>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace icp::rpc {

namespace {

void set_thread_name(const std::string& name) {
#ifdef _WIN32
  std::wstring wide(name.begin(), name.end());   // names are ASCII
  SetThreadDescription(GetCurrentThread(), wide.c_str());
#else
  (void)name;
#endif
}

}  // namespace

WorkerPool::WorkerPool(int threads, const std::string& name) {
  if (threads < 1) throw std::invalid_argument("worker pool needs at least one thread");
  threads_.reserve(static_cast<std::size_t>(threads));
  try {
    for (int i = 0; i < threads; ++i) {
      const std::string thread_name = name + "-" + std::to_string(i + 1);
      threads_.emplace_back([this, thread_name] {
        set_thread_name(thread_name);
        run();
      });
    }
  } catch (...) {
    stop();
    throw;
  }
  std::lock_guard lock(mutex_);
  for (const auto& t : threads_) ids_.push_back(t.get_id());
}

// Destroying the pool from one of its own workers is a programming error with no safe
// way out (the worker would run on in a destroyed object): stop() throws and, the
// destructor being noexcept, the process terminates. rpc::Server never does this.
WorkerPool::~WorkerPool() { stop(); }

bool WorkerPool::post(Job job) {
  {
    std::lock_guard lock(mutex_);
    if (stopping_) return false;
    queue_.push_back(std::move(job));
  }
  cv_.notify_one();
  return true;
}

void WorkerPool::stop(bool finish_queued) {
  std::deque<Job> discarded;
  {
    std::lock_guard lock(mutex_);
    if (std::find(ids_.begin(), ids_.end(), std::this_thread::get_id()) != ids_.end())
      throw std::logic_error("a worker pool cannot be stopped from one of its own workers");
    if (!stopping_) finish_queued_ = finish_queued;
    stopping_ = true;
    if (!finish_queued_) discarded.swap(queue_);
  }
  cv_.notify_all();
  for (auto& t : threads_)
    if (t.joinable()) t.join();
  // 'discarded' is destroyed here, outside the lock: jobs may hold resources.
}

bool WorkerPool::in_worker_thread() const {
  std::lock_guard lock(mutex_);
  return std::find(ids_.begin(), ids_.end(), std::this_thread::get_id()) != ids_.end();
}

void WorkerPool::run() {
  for (;;) {
    Job job;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (stopping_ && (queue_.empty() || !finish_queued_)) return;
      job = std::move(queue_.front());
      queue_.pop_front();
    }
    try {
      job();
    } catch (...) {
      // Jobs handle their own errors; nothing may escape a worker thread.
    }
  }
}

}  // namespace icp::rpc
