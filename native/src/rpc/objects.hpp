// objects.hpp - remote objects of a server and their leases (Phase 3, task 6).
//
// A handler exports an object with icp_object_export on the reply that carries its ID.
// The object is leased to the client that made the call: to its client ID ("cid" in the
// handshake), or to that one connection when the client sent none. While the client has
// a connection open, its objects live; when its last connection closes, a grace period
// starts, and a reconnect within it keeps them. Otherwise they are freed.
//
// A call on object 7f3a... is a request for the method "#7f3a....Grab"; "#7f3a....~"
// releases it. The free callback runs exactly once, after the last call on the object
// has finished, on a worker thread (inline when the server has stopped).
#pragma once

#include "icpservice.h"
#include "transport/io_runtime.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace asio {
class io_context;
}
namespace icp::transport {
class Session;
}

namespace icp::rpc {

// "#<16 hex digits>.<method>" -> id and method; nullopt when 'name' is not an object call.
struct ObjectCallName {
  std::uint64_t id = 0;
  std::string method;   // "~" = release
};
std::optional<ObjectCallName> parse_object_call(std::string_view name);
std::string object_call_name(std::uint64_t id, std::string_view method);
std::string object_text(std::uint64_t id);   // "object 7f3a..."

class RemoteObject {
 public:
  using Free = std::function<void(std::function<void()>)>;   // runs a job on a worker
  RemoteObject(std::uint64_t id, void* object, icp_object_handler handler, icp_object_free on_free, Free run_free)
      : id(id), object(object), handler(handler), on_free_(on_free), run_free_(std::move(run_free)) {}
  ~RemoteObject();   // runs on_free (through run_free)
  RemoteObject(const RemoteObject&) = delete;
  RemoteObject& operator=(const RemoteObject&) = delete;

  const std::uint64_t id;
  void* const object;
  const icp_object_handler handler;
  std::atomic<bool> gone{false};   // released, revoked or its lease ended: calls fail

 private:
  icp_object_free on_free_;
  Free run_free_;
};

class ObjectTable : public std::enable_shared_from_this<ObjectTable> {
 public:
  static constexpr std::chrono::milliseconds kDefaultGrace{10000};

  ObjectTable(std::shared_ptr<transport::IoRuntime> runtime, RemoteObject::Free run_free)
      : runtime_(std::move(runtime)), run_free_(std::move(run_free)) {}

  // Exports 'object', leased to the client of 'session'. Throws TransportError
  // (ICP_ERR_STATE) after close().
  std::uint64_t add(const std::shared_ptr<transport::Session>& session, void* object, icp_object_handler handler,
                    icp_object_free on_free);

  // The object for a call, nullptr if unknown. A request from a client keeps its lease
  // alive: it ends a grace period that had started.
  std::shared_ptr<RemoteObject> find(std::uint64_t id) const;
  void seen(const std::shared_ptr<transport::Session>& session);

  // "#id.~": true if released; false if unknown or not leased to this client.
  bool release_by(const transport::Session& session, std::uint64_t id);
  // icp_server_revoke, and objects of a reply that ended in an error: true if it existed.
  bool remove(std::uint64_t id);

  // A connection closed: its client's grace period starts when it was the last one.
  void session_closed(const transport::Session& session);

  // The server stops: every object is freed; later exports fail.
  void close();

  void set_grace(std::chrono::milliseconds grace) { grace_ms_ = grace.count(); }
  std::size_t count() const;

 private:
  // A client ID, or one connection of a client that sent none.
  struct LeaseKey {
    std::uint64_t client_id = 0;
    const transport::Session* session = nullptr;
    auto operator<=>(const LeaseKey&) const = default;
  };
  struct Lease {
    std::set<const transport::Session*> sessions;
    std::unordered_set<std::uint64_t> objects;
    std::uint64_t generation = 0;   // a newer grace period or a reconnect makes a timer stale
  };
  static LeaseKey key_of(const transport::Session& session);
  void start_grace(const LeaseKey& key, std::uint64_t generation, std::vector<std::shared_ptr<RemoteObject>>& freed);
  void grace_ended(const LeaseKey& key, std::uint64_t generation);
  void take_lease(Lease& lease, std::vector<std::shared_ptr<RemoteObject>>& freed);   // under mutex_

  const std::shared_ptr<transport::IoRuntime> runtime_;
  const RemoteObject::Free run_free_;
  std::atomic<std::int64_t> grace_ms_{kDefaultGrace.count()};
  std::atomic<bool> has_leases_{false};

  mutable std::mutex mutex_;
  bool closed_ = false;
  std::unordered_map<std::uint64_t, std::shared_ptr<RemoteObject>> objects_;
  std::unordered_map<std::uint64_t, LeaseKey> holder_;   // object -> lease
  std::map<LeaseKey, Lease> leases_;
};

}  // namespace icp::rpc
