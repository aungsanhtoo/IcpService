// worker_pool.hpp - threads that run handlers, so they never block the I/O threads.
//
// Report Section 9.1: handlers run on DLL worker threads, never on the I/O threads and
// never on the application's thread. A slow handler delays other handlers only when
// all workers are busy; reads and writes of every connection go on.
#pragma once

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace icp::rpc {

class WorkerPool {
 public:
  using Job = std::function<void()>;

  // Starts 'threads' workers, named "<name>-1", "<name>-2", ... in debuggers.
  WorkerPool(int threads, const std::string& name);
  ~WorkerPool();   // stop()

  WorkerPool(const WorkerPool&) = delete;
  WorkerPool& operator=(const WorkerPool&) = delete;

  // Queues a job. Returns false once the pool is stopping. Exceptions from jobs are
  // caught and dropped: a job reports its own errors.
  bool post(Job job);

  // Discards queued jobs (or, with finish_queued, runs them first), waits for running
  // ones and joins the workers. Jobs posted after stop() began are refused. Idempotent.
  // Must not be called from a worker of this pool (it would wait for itself):
  // throws std::logic_error in that case.
  void stop(bool finish_queued = false);

  bool in_worker_thread() const;
  std::size_t thread_count() const { return threads_.size(); }

 private:
  void run();

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Job> queue_;
  bool stopping_ = false;
  bool finish_queued_ = false;
  std::vector<std::thread> threads_;
  std::vector<std::thread::id> ids_;   // fixed after construction
};

}  // namespace icp::rpc
