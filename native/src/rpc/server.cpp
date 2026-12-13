// server.cpp - see server.hpp.

#include "rpc/server.hpp"

#include "protocol/frame.hpp"
#include "rpc/msgpack_scan.hpp"
#include "rpc/worker_pool.hpp"
#include "transport/errors.hpp"
#include "transport/server.hpp"

#include <atomic>
#include <cstdio>
#include <shared_mutex>
#include <unordered_map>

namespace icp::rpc {

using protocol::Frame;
using protocol::FrameType;
using transport::Session;
using transport::TransportError;

namespace {

void send_error(const std::shared_ptr<Session>& session, std::uint64_t request_id, int code,
                std::string message) {
  Frame f;
  f.type = FrameType::Error;
  f.request_id = request_id;
  f.payload = protocol::encode_error({code, std::move(message)});
  session->send(f);
}

std::string hex(std::uint64_t v) {
  char buf[24];
  std::snprintf(buf, sizeof buf, "0x%016llx", static_cast<unsigned long long>(v));
  return buf;
}

// Checks a typed request against its method. Returns "" if it may be dispatched.
std::string check_typed(const TypedMethod& m, std::span<const std::uint8_t> payload) {
  TypedRequest request;
  std::string error;
  if (!scan_typed_request(payload, request, error)) return "'" + m.method + "': " + error;
  if (request.signature != m.signature)
    return "signature mismatch for '" + m.method + "' version " + std::to_string(m.version) +
           ": caller and server use different definitions of the method (caller " +
           hex(request.signature) + ", server " + hex(m.signature) + ")";
  if (request.arg_count < m.min_args || request.arg_count > m.max_args) {
    const std::string expected = m.min_args == m.max_args
                                     ? std::to_string(m.min_args)
                                     : std::to_string(m.min_args) + " to " + std::to_string(m.max_args);
    return "'" + m.method + "' expects " + expected + " argument(s), got " + std::to_string(request.arg_count);
  }
  return {};
}

// Runs one handler on a worker thread and sends its reply.
void run_handler(const std::shared_ptr<Session>& session, const Method& method, const Frame& request,
                 bool reply_wanted) {
  const std::uint64_t id = request.request_id;
  if (method.typed) {
    if (std::string error = check_typed(*method.typed, request.payload); !error.empty()) {
      if (reply_wanted) send_error(session, id, ICP_ERR_PROTOCOL, std::move(error));
      return;
    }
  }

  icp_reply reply;
  reply.max_payload = session->max_payload();
  int status = ICP_ERR_INTERNAL;
  try {
    status = method.fn(request.payload.data(), request.payload.size(), &reply, method.user_data);
  } catch (...) {
    // A C handler cannot throw; a C++ handler that lets an exception escape is a bug,
    // reported to the caller instead of ending the process.
    reply.state = icp_reply::State::Error;
    reply.error = "handler for '" + method.name + "' threw an exception";
  }
  if (!reply_wanted) return;

  switch (reply.state) {
    case icp_reply::State::Error:
      return send_error(session, id, ICP_ERR_REMOTE, std::move(reply.error));
    case icp_reply::State::Empty:
      if (status != ICP_OK)
        return send_error(session, id, ICP_ERR_REMOTE,
                          "handler for '" + method.name + "' failed with status " + std::to_string(status));
      [[fallthrough]];
    case icp_reply::State::Result: {
      Frame response;
      response.type = FrameType::Response;
      response.request_id = id;
      response.payload = std::move(reply.payload);
      return session->send(response);
    }
  }
}

}  // namespace

struct Server::Core {
  explicit Core(std::size_t max_count, std::size_t max_bytes) : max_queued(max_count), max_queued_bytes(max_bytes) {}

  std::shared_mutex methods_mutex;
  std::unordered_map<std::string, std::shared_ptr<const Method>> methods;

  // Set by start before the transport runs; not changed while it runs.
  std::unique_ptr<WorkerPool> pool;
  std::shared_ptr<transport::Server> transport;

  // Requests waiting for a worker (admission control).
  const std::size_t max_queued;
  const std::size_t max_queued_bytes;
  std::atomic<std::size_t> queued{0};
  std::atomic<std::size_t> queued_bytes{0};
  std::atomic<std::uint64_t> dropped{0};

  // Reserves room for one request; false if a limit would be exceeded.
  bool admit(std::size_t bytes) {
    const std::size_t n = queued.fetch_add(1) + 1;
    const std::size_t b = queued_bytes.fetch_add(bytes) + bytes;
    if (n <= max_queued && b <= max_queued_bytes) return true;
    release(bytes);
    return false;
  }
  void release(std::size_t bytes) {
    queued.fetch_sub(1);
    queued_bytes.fetch_sub(bytes);
  }

  // Runs on the connection's I/O strand.
  void dispatch(const std::shared_ptr<Session>& session, Frame&& frame) {
    const bool reply_wanted =
        frame.type == FrameType::Request && !(frame.flags & protocol::FrameFlags::NoReply);
    std::shared_ptr<const Method> method;
    {
      std::shared_lock lock(methods_mutex);
      if (const auto it = methods.find(frame.method); it != methods.end()) method = it->second;
    }
    if (!method) {
      if (reply_wanted) send_error(session, frame.request_id, ICP_ERR_NOT_FOUND, "unknown method '" + frame.method + "'");
      return;
    }
    const std::uint64_t id = frame.request_id;
    const std::size_t bytes = frame.payload.size();
    if (!admit(bytes)) {
      if (reply_wanted)
        send_error(session, id, ICP_ERR_BUSY,
                   "server is busy: " + std::to_string(queued.load()) + " requests are waiting for a worker; retry later");
      else
        ++dropped;
      return;
    }
    auto request = std::make_shared<const Frame>(std::move(frame));
    // 'this' is safe in the job: jobs run only while the pool exists, and the pool is
    // owned by this Core.
    const bool posted = pool->post([this, session, method, request, reply_wanted, bytes] {
      release(bytes);   // no longer waiting
      try {
        run_handler(session, *method, *request, reply_wanted);
      } catch (const std::exception& ex) {   // e.g. out of memory while encoding the reply
        if (reply_wanted) send_error(session, request->request_id, ICP_ERR_INTERNAL, ex.what());
      }
    });
    if (!posted) {
      release(bytes);
      if (reply_wanted) send_error(session, id, ICP_ERR_STATE, "server is stopping");
    }
  }
};

Server::Server(transport::Endpoint endpoint, ServerOptions options,
               std::shared_ptr<transport::IoRuntime> runtime)
    : endpoint_(std::move(endpoint)),
      options_(std::move(options)),
      runtime_(runtime ? std::move(runtime) : transport::IoRuntime::shared()),
      core_(std::make_shared<Core>(options_.max_queued, options_.max_queued_bytes)) {}

Server::~Server() { stop(); }

void Server::add(Method method) {
  if (!method.fn) throw TransportError(ICP_ERR_INVALID_ARG, "handler is NULL");
  if (method.name.empty()) throw TransportError(ICP_ERR_INVALID_ARG, "method name is empty");
  if (method.name.size() > protocol::kMaxMethodLength)
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "method name is longer than " + std::to_string(protocol::kMaxMethodLength) + " bytes");

  std::lock_guard lock(mutex_);
  if (state_ == State::Stopped) throw TransportError(ICP_ERR_STATE, "server is stopped");
  if (state_ == State::Running && !options_.allow_late_registration)
    throw TransportError(ICP_ERR_STATE, "register methods before starting the server ('" + method.name + "')");

  std::unique_lock methods_lock(core_->methods_mutex);
  auto [it, inserted] = core_->methods.try_emplace(method.name, nullptr);
  if (!inserted) throw TransportError(ICP_ERR_INVALID_ARG, "method '" + method.name + "' is already registered");
  try {
    it->second = std::make_shared<const Method>(std::move(method));
  } catch (...) {
    core_->methods.erase(it);
    throw;
  }
}

void Server::start(int worker_threads) {
  if (worker_threads == 0) worker_threads = kDefaultWorkers;
  if (worker_threads < 0 || worker_threads > kMaxWorkers)
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "worker_threads must be 0 (default) to " + std::to_string(kMaxWorkers));

  std::lock_guard lock(mutex_);
  if (state_ != State::Created)
    throw TransportError(ICP_ERR_STATE, state_ == State::Running ? "server is already started" : "server is stopped");

  core_->pool = std::make_unique<WorkerPool>(worker_threads, "icp-worker");
  core_->transport = transport::Server::create(endpoint_, transport::ServerOptions{options_.auth_token}, runtime_);
  try {
    core_->transport->start([weak = std::weak_ptr<Core>(core_)](const std::shared_ptr<Session>& session, Frame&& frame) {
      if (auto core = weak.lock()) core->dispatch(session, std::move(frame));
    });
  } catch (...) {
    core_->transport.reset();
    core_->pool.reset();   // joins the idle workers
    throw;
  }
  endpoint_text_ = core_->transport->local_endpoint().to_string();
  state_ = State::Running;
}

void Server::stop() {
  {
    std::lock_guard lock(mutex_);
    if (state_ == State::Stopped) return;
    if (core_->pool && core_->pool->in_worker_thread())
      throw TransportError(ICP_ERR_STATE, "a server cannot be stopped from one of its own handlers");
    const bool was_running = state_ == State::Running;
    state_ = State::Stopped;
    if (!was_running) return;
  }
  // Outside the lock: running handlers may still call add() (default server).
  core_->transport->stop();   // no new requests; connections close
  core_->pool->stop();        // queued requests dropped, running handlers finish
}

bool Server::in_handler_thread() const {
  std::lock_guard lock(mutex_);
  return core_->pool && core_->pool->in_worker_thread();
}

std::uint64_t Server::dropped_notifications() const { return core_->dropped.load(); }

bool Server::is_running() const {
  std::lock_guard lock(mutex_);
  return state_ == State::Running;
}

}  // namespace icp::rpc
