// connection_pool.cpp - see connection_pool.hpp.

#include "rpc/connection_pool.hpp"

#include "rpc/call_context.hpp"

#include <algorithm>
#include <vector>

namespace icp::rpc {

using Clock = std::chrono::steady_clock;
using transport::CallResult;
using transport::Client;
using transport::TransportError;

ConnectionPool::ConnectionPool(transport::ClientOptions options, std::shared_ptr<transport::IoRuntime> runtime)
    : options_(std::move(options)), runtime_(runtime ? std::move(runtime) : transport::IoRuntime::shared()) {
  // One client identity for every connection of the pool, also after reconnects: servers
  // keep the objects leased to it while it reconnects.
  if (!options_.client_id) options_.client_id = random_id();
}

ConnectionPool::~ConnectionPool() { close_all(); }

void ConnectionPool::set_tls(std::shared_ptr<transport::TlsContext> tls) {
  std::lock_guard lock(mutex_);
  options_.tls = std::move(tls);
}

std::shared_ptr<Client> ConnectionPool::get(const transport::Endpoint& peer, std::chrono::milliseconds timeout) {
  std::shared_ptr<Slot> slot;
  {
    std::lock_guard lock(mutex_);
    auto& entry = slots_[peer.to_string()];
    if (!entry) entry = std::make_shared<Slot>();
    slot = entry;
  }
  // Only callers of this peer wait here, for example while another thread connects.
  std::lock_guard lock(slot->mutex);
  if (slot->client && slot->client->is_open()) return slot->client;
  slot->client.reset();   // closed by the server or the network: replace it
  transport::ClientOptions options;
  {
    std::lock_guard pool_lock(mutex_);
    options = options_;
  }
  slot->client = Client::connect(peer, std::move(options), timeout, runtime_);
  return slot->client;
}

std::shared_ptr<Client> ConnectionPool::try_get(const transport::Endpoint& peer) {
  std::shared_ptr<Slot> slot;
  {
    std::lock_guard lock(mutex_);
    const auto it = slots_.find(peer.to_string());
    if (it == slots_.end()) return nullptr;
    slot = it->second;
  }
  std::unique_lock lock(slot->mutex, std::try_to_lock);
  if (lock.owns_lock() && slot->client && slot->client->is_open()) return slot->client;
  return nullptr;
}

CallResult ConnectionPool::call(const transport::Endpoint& peer, std::string_view method,
                                std::span<const std::uint8_t> request, std::chrono::milliseconds timeout,
                                std::optional<protocol::Context> context,
                                std::shared_ptr<transport::CancelTarget> cancel) {
  try {
    const auto start = Clock::now();
    std::shared_ptr<Client> client = get(peer, timeout);
    if (timeout.count() >= 0) {
      // One timeout for connect and call together.
      const auto used = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
      timeout = std::max(timeout - used, std::chrono::milliseconds(0));
      if (context) context->dl_ms = timeout.count();
    }
    return client->call(method, request, timeout, context, std::move(cancel));
  } catch (const TransportError& ex) {
    return CallResult{ex.status(), {}, ex.what(), {}, {}};
  } catch (const std::exception& ex) {
    return CallResult{ICP_ERR_INTERNAL, {}, ex.what(), {}, {}};
  }
}

void ConnectionPool::close_all() {
  std::unordered_map<std::string, std::shared_ptr<Slot>> slots;
  {
    std::lock_guard lock(mutex_);
    slots.swap(slots_);
  }
  for (auto& [key, slot] : slots) {
    std::shared_ptr<Client> client;
    {
      std::lock_guard lock(slot->mutex);   // waits for a connect in progress
      client = std::move(slot->client);
    }
    if (client) client->close();
  }
}

std::size_t ConnectionPool::open_count() const {
  std::vector<std::shared_ptr<Slot>> slots;
  {
    std::lock_guard lock(mutex_);
    for (const auto& [key, slot] : slots_) slots.push_back(slot);
  }
  std::size_t n = 0;
  for (const auto& slot : slots) {
    std::lock_guard lock(slot->mutex);
    if (slot->client && slot->client->is_open()) ++n;
  }
  return n;
}

}  // namespace icp::rpc
