// objects.cpp - see objects.hpp.

#include "rpc/objects.hpp"

#include "rpc/call_context.hpp"
#include "transport/errors.hpp"
#include "transport/session.hpp"

#include <asio/steady_timer.hpp>

#include <cstdio>

namespace icp::rpc {

namespace {

// Runs on_free(object) when destroyed: when its job ran, or when a stopping worker pool
// dropped the job without running it. So on_free runs exactly once either way.
struct FreeOnce {
  FreeOnce(icp_object_free f, void* o) : fn(f), object(o) {}
  FreeOnce(const FreeOnce&) = delete;   // a copy would free twice
  FreeOnce& operator=(const FreeOnce&) = delete;
  ~FreeOnce() {
    if (fn) fn(object);
  }
  icp_object_free fn;
  void* object;
};

}  // namespace

std::optional<ObjectCallName> parse_object_call(std::string_view name) {
  if (name.size() < 19 || name[0] != '#' || name[17] != '.') return std::nullopt;
  std::uint64_t id = 0;
  for (std::size_t i = 1; i < 17; ++i) {
    const char c = name[i];
    int d;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
    else return std::nullopt;
    id = id << 4 | static_cast<std::uint64_t>(d);
  }
  return ObjectCallName{id, std::string(name.substr(18))};
}

std::string object_call_name(std::uint64_t id, std::string_view method) {
  char buf[20];
  std::snprintf(buf, sizeof buf, "#%016llx.", static_cast<unsigned long long>(id));
  return std::string(buf) + std::string(method);
}

std::string object_text(std::uint64_t id) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "object %016llx", static_cast<unsigned long long>(id));
  return buf;
}

RemoteObject::~RemoteObject() {
  if (!on_free_) return;
  auto job = std::make_shared<FreeOnce>(on_free_, object);
  try {
    if (run_free_) {
      run_free_([job]() mutable { job.reset(); });   // dropped or run: freed either way
      return;
    }
  } catch (...) {   // out of memory: free here
  }
}

ObjectTable::LeaseKey ObjectTable::key_of(const transport::Session& session) {
  return session.client_id ? LeaseKey{session.client_id, nullptr} : LeaseKey{0, &session};
}

std::uint64_t ObjectTable::add(const std::shared_ptr<transport::Session>& session, void* object,
                               icp_object_handler handler, icp_object_free on_free) {
  std::shared_ptr<RemoteObject> entry;
  std::uint64_t id;
  {
    std::lock_guard lock(mutex_);
    if (closed_)   // not ours: the caller keeps the object and gets the error
      throw transport::TransportError(ICP_ERR_STATE, "the server is stopping: no objects can be exported");
    do id = random_id();
    while (objects_.count(id));
    entry = std::make_shared<RemoteObject>(id, object, handler, on_free, run_free_);
    const LeaseKey key = key_of(*session);
    Lease& lease = leases_[key];
    lease.objects.insert(id);
    if (lease.sessions.insert(session.get()).second) ++lease.generation;
    objects_.emplace(id, entry);
    holder_.emplace(id, key);
    has_leases_ = true;
  }
  // Closed before the lease saw it: session_closed may have run already. Running its
  // part again is harmless (it only acts on a session it still finds).
  if (!session->is_open()) session_closed(*session);
  return id;
}

std::shared_ptr<RemoteObject> ObjectTable::find(std::uint64_t id) const {
  std::lock_guard lock(mutex_);
  const auto it = objects_.find(id);
  return it == objects_.end() ? nullptr : it->second;
}

void ObjectTable::seen(const std::shared_ptr<transport::Session>& session) {
  if (!has_leases_.load(std::memory_order_relaxed)) return;
  std::lock_guard lock(mutex_);
  const auto it = leases_.find(key_of(*session));
  if (it == leases_.end()) return;
  if (it->second.sessions.insert(session.get()).second) ++it->second.generation;   // a reconnect: no grace
}

void ObjectTable::take_lease(Lease& lease, std::vector<std::shared_ptr<RemoteObject>>& freed) {
  for (const std::uint64_t id : lease.objects) {
    if (const auto it = objects_.find(id); it != objects_.end()) {
      it->second->gone = true;
      freed.push_back(std::move(it->second));
      objects_.erase(it);
    }
    holder_.erase(id);
  }
  lease.objects.clear();
}

bool ObjectTable::release_by(const transport::Session& session, std::uint64_t id) {
  std::shared_ptr<RemoteObject> freed;   // dropped outside the lock
  {
    std::lock_guard lock(mutex_);
    const auto h = holder_.find(id);
    if (h == holder_.end() || !(h->second == key_of(session))) return false;
    const auto l = leases_.find(h->second);
    if (l != leases_.end()) {
      l->second.objects.erase(id);
      if (l->second.objects.empty() && l->second.sessions.empty()) leases_.erase(l);
    }
    holder_.erase(h);
    const auto o = objects_.find(id);
    o->second->gone = true;
    freed = std::move(o->second);
    objects_.erase(o);
  }
  return true;
}

bool ObjectTable::remove(std::uint64_t id) {
  std::shared_ptr<RemoteObject> freed;
  {
    std::lock_guard lock(mutex_);
    const auto o = objects_.find(id);
    if (o == objects_.end()) return false;
    if (const auto h = holder_.find(id); h != holder_.end()) {
      if (const auto l = leases_.find(h->second); l != leases_.end()) {
        l->second.objects.erase(id);
        if (l->second.objects.empty() && l->second.sessions.empty()) leases_.erase(l);
      }
      holder_.erase(h);
    }
    o->second->gone = true;
    freed = std::move(o->second);
    objects_.erase(o);
  }
  return true;
}

void ObjectTable::session_closed(const transport::Session& session) {
  if (!has_leases_.load()) return;
  std::vector<std::shared_ptr<RemoteObject>> freed;
  {
    std::lock_guard lock(mutex_);
    const LeaseKey key = key_of(session);
    const auto it = leases_.find(key);
    if (it == leases_.end() || it->second.sessions.erase(&session) == 0 || !it->second.sessions.empty()) return;
    const std::uint64_t generation = ++it->second.generation;
    if (key.session || grace_ms_.load() <= 0) {   // one connection's objects, or no grace
      take_lease(it->second, freed);
      leases_.erase(it);
    } else {
      start_grace(key, generation, freed);
    }
  }
}

void ObjectTable::start_grace(const LeaseKey& key, std::uint64_t generation,
                              std::vector<std::shared_ptr<RemoteObject>>& freed) {
  try {
    auto timer = std::make_shared<asio::steady_timer>(runtime_->context(), std::chrono::milliseconds(grace_ms_.load()));
    std::weak_ptr<ObjectTable> weak = weak_from_this();
    timer->async_wait([timer, weak, key, generation](const std::error_code& ec) {
      if (ec) return;
      if (auto self = weak.lock()) self->grace_ended(key, generation);
    });
  } catch (...) {   // no timer: free now rather than never
    const auto it = leases_.find(key);
    take_lease(it->second, freed);
    leases_.erase(it);
  }
}

void ObjectTable::grace_ended(const LeaseKey& key, std::uint64_t generation) {
  std::vector<std::shared_ptr<RemoteObject>> freed;
  {
    std::lock_guard lock(mutex_);
    const auto it = leases_.find(key);
    if (it == leases_.end() || it->second.generation != generation || !it->second.sessions.empty()) return;
    take_lease(it->second, freed);
    leases_.erase(it);
  }
}

void ObjectTable::close() {
  std::unordered_map<std::uint64_t, std::shared_ptr<RemoteObject>> all;
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
    all.swap(objects_);
    holder_.clear();
    leases_.clear();   // grace timers find nothing
  }
  for (auto& [id, object] : all) object->gone = true;
}

std::size_t ObjectTable::count() const {
  std::lock_guard lock(mutex_);
  return objects_.size();
}

}  // namespace icp::rpc
