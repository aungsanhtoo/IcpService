// subscriptions.hpp - the events a client handle subscribed to (Phase 4, task 1).
//
// A client subscribes to a topic with a "#sub" request; the server then sends it an
// Event frame for every icp_server_publish of that topic. Events arrive on an I/O
// thread; they are queued here and handed to the callbacks by one dispatch thread per
// client handle, in order, so a slow callback never holds up the I/O threads.
//
// The queue is bounded like the server's: at most kMaxEvents events or kMaxBytes bytes
// wait. When it is full the oldest waiting event is dropped, and the next event of its
// topic reports it in 'dropped', together with the server's own drops.
//
// When the connection closes, the dispatch thread connects again (backing off from
// 100 ms to 5 s) and subscribes to every topic again. Events published meanwhile are lost.
//
// After unsubscribe() or stop() returns, the callback concerned never runs again, so a
// binding may free what the callback uses (except when called from the callback itself).
#pragma once

#include "rpc/connection_pool.hpp"
#include "transport/endpoint.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace icp::rpc {

class Subscriptions : public std::enable_shared_from_this<Subscriptions> {
 public:
  static constexpr std::size_t kMaxEvents = 1000;
  static constexpr std::size_t kMaxBytes = 16u * 1024 * 1024;

  using Callback = std::function<void(const std::string& topic, std::span<const std::uint8_t> data, std::uint64_t dropped)>;

  // 'pool' must stay valid while the dispatch thread runs: 'keep_alive' owns it and is
  // released by the thread when it ends.
  Subscriptions(transport::Endpoint endpoint, ConnectionPool& pool, std::chrono::milliseconds timeout,
                std::shared_ptr<void> keep_alive);
  ~Subscriptions();

  // Throws TransportError: ICP_ERR_INVALID_ARG (bad topic), ICP_ERR_STATE (already
  // subscribed, or stopped), or the error of connecting or of the "#sub" request.
  void subscribe(const std::string& topic, Callback callback);
  // Throws TransportError(ICP_ERR_NOT_FOUND) if not subscribed.
  void unsubscribe(const std::string& topic);
  // Ends the dispatch thread; no callback runs after it returns. Idempotent.
  void stop();

  std::size_t count() const;

 private:
  struct Event {
    std::string topic;
    std::vector<std::uint8_t> data;
    std::uint64_t dropped = 0;
  };

  std::shared_ptr<transport::Client> connection();   // open, with our handlers installed
  void on_event(std::string topic, std::vector<std::uint8_t> data, std::uint64_t dropped);
  void on_closed();
  void run();
  void resubscribe();
  bool on_dispatch_thread() const { return std::this_thread::get_id() == thread_id_; }

  const transport::Endpoint endpoint_;
  ConnectionPool& pool_;
  const std::chrono::milliseconds timeout_;

  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::map<std::string, std::shared_ptr<Callback>> callbacks_;
  std::deque<Event> queue_;
  std::size_t queue_bytes_ = 0;
  std::unordered_map<std::string, std::uint64_t> drops_;   // dropped here, not yet reported
  std::weak_ptr<transport::Client> connection_;
  bool reconnect_ = false;
  bool stopped_ = false;
  std::string running_;            // topic whose callback runs now ("" if none)
  std::shared_ptr<void> keep_alive_;
  std::thread thread_;
  std::thread::id thread_id_;
};

}  // namespace icp::rpc
