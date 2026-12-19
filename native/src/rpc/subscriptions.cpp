// subscriptions.cpp - see subscriptions.hpp.
#include "rpc/subscriptions.hpp"

#include "rpc/server.hpp"   // check_topic, kSubscribeMethod
#include "transport/errors.hpp"

#include <algorithm>

namespace icp::rpc {

using transport::TransportError;

namespace {

std::span<const std::uint8_t> bytes_of(const std::string& text) {
  return {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()};
}

}  // namespace

Subscriptions::Subscriptions(transport::Endpoint endpoint, ConnectionPool& pool, std::chrono::milliseconds timeout,
                             std::shared_ptr<void> keep_alive)
    : endpoint_(std::move(endpoint)), pool_(pool), timeout_(timeout), keep_alive_(std::move(keep_alive)) {}

Subscriptions::~Subscriptions() {
  if (thread_.joinable()) thread_.detach();   // only reached on the dispatch thread itself
}

std::size_t Subscriptions::count() const {
  std::lock_guard lock(mutex_);
  return callbacks_.size();
}

std::shared_ptr<transport::Client> Subscriptions::connection() {
  auto client = pool_.get(endpoint_, timeout_);
  bool install = false;
  {
    std::lock_guard lock(mutex_);
    if (connection_.lock() != client) {
      connection_ = client;
      install = true;
    }
  }
  if (install) {
    std::weak_ptr<Subscriptions> weak = weak_from_this();
    client->set_event_handler([weak](std::string topic, std::vector<std::uint8_t> data, std::uint64_t dropped) {
      if (auto self = weak.lock()) self->on_event(std::move(topic), std::move(data), dropped);
    });
    client->set_closed_handler([weak] {
      if (auto self = weak.lock()) self->on_closed();
    });
  }
  return client;
}

void Subscriptions::subscribe(const std::string& topic, Callback callback) {
  {
    std::lock_guard lock(mutex_);
    if (stopped_) throw TransportError(ICP_ERR_STATE, "the client is closed");
    if (!thread_.joinable()) {
      thread_ = std::thread([self = shared_from_this()] { self->run(); });
      thread_id_ = thread_.get_id();
    }
  }
  if (auto error = check_topic(topic); !error.empty()) throw TransportError(ICP_ERR_INVALID_ARG, error);
  {
    std::lock_guard lock(mutex_);
    if (callbacks_.count(topic)) throw TransportError(ICP_ERR_STATE, "already subscribed to '" + topic + "'");
    callbacks_[topic] = std::make_shared<Callback>(std::move(callback));
  }
  try {
    const auto client = connection();
    auto result = client->call(kSubscribeMethod, bytes_of(topic), timeout_);
    if (result.status != ICP_OK) throw TransportError(result.status, result.error);
  } catch (...) {
    std::lock_guard lock(mutex_);
    callbacks_.erase(topic);
    throw;
  }
}

void Subscriptions::unsubscribe(const std::string& topic) {
  std::shared_ptr<transport::Client> client;
  {
    std::unique_lock lock(mutex_);
    if (!callbacks_.erase(topic)) throw TransportError(ICP_ERR_NOT_FOUND, "not subscribed to '" + topic + "'");
    for (auto it = queue_.begin(); it != queue_.end();) {
      if (it->topic == topic) {
        queue_bytes_ -= it->data.size();
        it = queue_.erase(it);
      } else {
        ++it;
      }
    }
    drops_.erase(topic);
    if (!on_dispatch_thread()) cv_.wait(lock, [&] { return running_ != topic; });
    client = connection_.lock();
  }
  if (client && client->is_open()) client->notify(kUnsubscribeMethod, bytes_of(topic));   // best effort
}

void Subscriptions::stop() {
  std::unique_lock lock(mutex_);
  if (stopped_) return;
  stopped_ = true;
  callbacks_.clear();
  queue_.clear();
  queue_bytes_ = 0;
  cv_.notify_all();
  if (!on_dispatch_thread()) cv_.wait(lock, [&] { return running_.empty(); });
  // The thread ends at its next check of 'stopped_' (it may be connecting); it owns a
  // reference to this object and releases keep_alive_ when it ends.
  if (thread_.joinable()) {
    thread_.detach();
    return;
  }
  // No thread was started: nothing else breaks the cycle state -> this -> keep_alive_.
  auto keep_alive = std::move(keep_alive_);
  lock.unlock();
}

void Subscriptions::on_event(std::string topic, std::vector<std::uint8_t> data, std::uint64_t dropped) {
  std::lock_guard lock(mutex_);
  if (stopped_ || !callbacks_.count(topic)) return;   // a late event after unsubscribing
  while (!queue_.empty() && (queue_.size() + 1 > kMaxEvents || queue_bytes_ + data.size() > kMaxBytes)) {
    const std::string old = queue_.front().topic;
    const std::uint64_t lost = 1 + queue_.front().dropped;   // it carried earlier drops too
    queue_bytes_ -= queue_.front().data.size();
    queue_.pop_front();
    const auto next = std::find_if(queue_.begin(), queue_.end(), [&](const Event& e) { return e.topic == old; });
    if (next != queue_.end()) next->dropped += lost;
    else drops_[old] += lost;
  }
  if (const auto d = drops_.find(topic); d != drops_.end()) {
    dropped += d->second;
    drops_.erase(d);
  }
  queue_bytes_ += data.size();
  queue_.push_back({std::move(topic), std::move(data), dropped});
  cv_.notify_all();
}

void Subscriptions::on_closed() {
  std::lock_guard lock(mutex_);
  if (stopped_ || callbacks_.empty()) return;
  reconnect_ = true;
  cv_.notify_all();
}

void Subscriptions::run() {
  std::unique_lock lock(mutex_);
  while (true) {
    cv_.wait(lock, [&] { return stopped_ || reconnect_ || !queue_.empty(); });
    if (stopped_) break;
    if (!queue_.empty()) {
      Event event = std::move(queue_.front());
      queue_.pop_front();
      queue_bytes_ -= event.data.size();
      const auto it = callbacks_.find(event.topic);
      if (it == callbacks_.end()) continue;
      const std::shared_ptr<Callback> callback = it->second;
      running_ = event.topic;
      lock.unlock();
      try {
        (*callback)(event.topic, event.data, event.dropped);
      } catch (...) {   // the C API's callbacks cannot throw; a binding reports its own errors
      }
      lock.lock();
      running_.clear();
      cv_.notify_all();
      continue;
    }
    reconnect_ = false;
    lock.unlock();
    resubscribe();
    lock.lock();
  }
  lock.unlock();
  keep_alive_.reset();   // may destroy the client state, and with it this object's owner
}

void Subscriptions::resubscribe() {
  auto delay = std::chrono::milliseconds(100);
  while (true) {
    std::vector<std::string> topics;
    {
      std::lock_guard lock(mutex_);
      if (stopped_) return;
      for (const auto& [topic, callback] : callbacks_) topics.push_back(topic);
    }
    if (topics.empty()) return;
    try {
      const auto client = connection();
      bool ok = true;
      for (const auto& topic : topics) {
        if (client->call(kSubscribeMethod, bytes_of(topic), timeout_).status != ICP_OK) {
          ok = false;
          break;
        }
      }
      if (ok) return;
      client->close();
    } catch (const std::exception&) {   // not reachable yet: try again
    }
    std::unique_lock lock(mutex_);
    if (cv_.wait_for(lock, delay, [&] { return stopped_; })) return;
    delay = std::min(delay * 2, std::chrono::milliseconds(5000));
  }
}

}  // namespace icp::rpc
