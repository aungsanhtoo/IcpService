// session.hpp - one connection: frame read loop, write queue, close (report Section 5).
//
// All work of a session runs on its strand (the executor of its stream), so reads,
// writes and close never race. send() and close() may be called from any thread.
// Session is the interface used by servers and clients; StreamSession implements it
// for any Asio stream (TCP socket, TLS stream, Windows named pipe).
#pragma once

#include "protocol/frame.hpp"

#include <asio/any_io_executor.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/socket_base.hpp>
#include <asio/ssl/error.hpp>
#include <asio/write.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace icp::transport {

class Session : public std::enable_shared_from_this<Session> {
 public:
  using FrameHandler = std::function<void(const std::shared_ptr<Session>&, protocol::Frame&&)>;
  using CloseHandler = std::function<void(const std::shared_ptr<Session>&, const std::string& reason)>;
  using Buffer = std::shared_ptr<const std::vector<std::uint8_t>>;

  virtual ~Session() = default;

  // Starts the read loop. on_frame runs on the session's strand for every valid frame;
  // on_close runs once when the session closes for any reason.
  virtual void start(FrameHandler on_frame, CloseHandler on_close) = 0;

  // Queues an encoded frame. With close_after, the session closes once it is written
  // (used to deliver an error before disconnecting).
  virtual void send_bytes(Buffer bytes, bool close_after = false) = 0;

  // Events (Phase 4): the most events, and event bytes, a connection holds waiting to be
  // written. When a new event would exceed either, the oldest waiting event is dropped
  // (never the one being written); the next event of the same topic then carries the
  // number dropped in its request_id. A slow subscriber never blocks the publisher.
  struct EventLimits {
    std::size_t max_events = 1000;
    std::size_t max_bytes = 16u * 1024 * 1024;
  };
  // Queues an encoded Event frame of 'topic' (request_id 0) under 'limits'.
  virtual void send_event(const std::string& topic, Buffer bytes, EventLimits limits) = 0;
  // Events dropped on this connection so far (for tests and diagnostics).
  std::uint64_t dropped_events() const { return dropped_events_.load(); }

  // Encodes and queues a frame. Throws std::invalid_argument for an invalid frame.
  void send(const protocol::Frame& frame, bool close_after = false) {
    send_bytes(std::make_shared<const std::vector<std::uint8_t>>(protocol::encode(frame, max_payload_)),
               close_after);
  }

  virtual void close(std::string reason) = 0;
  virtual bool is_open() const = 0;
  virtual asio::any_io_executor executor() = 0;

  const std::string& peer() const { return peer_; }
  std::uint32_t max_payload() const { return max_payload_; }

  // Set by the server once the handshake has succeeded.
  std::atomic<bool> authenticated{false};
  // The client's "cid" from its handshake (0: none); set before 'authenticated'.
  std::uint64_t client_id = 0;
  // The client announced "ev" (understands Event frames); set before 'authenticated'.
  bool events = false;

  // The peer's verified name (Phase 5): the identity of its certificate over TLS (see
  // certificate_identity), the client's Windows account over a pipe (set by the server at
  // the handshake, through 'identify'), "" over plain TCP. On a server, 'refusal' says why
  // this peer is refused ("" if it is not): its handshake is then answered with
  // ICP_ERR_AUTH and this text. Set on the session's strand before 'authenticated'.
  std::string identity;
  std::string refusal;
  // Pipes: reads the client's account; called once, on the strand, after the first read
  // (impersonating a pipe client needs data read from it).
  std::function<std::string()> identify;
  // The connection ended with a TLS error (a certificate the peer refused, ...): a client
  // reports ICP_ERR_AUTH for it during the handshake.
  bool tls_failed() const { return tls_failed_.load(); }

  // The topics the client subscribed to (Phase 4). Thread-safe.
  bool subscribe(const std::string& topic) {
    std::lock_guard lock(topics_mutex_);
    return topics_.insert(topic).second;
  }
  bool unsubscribe(const std::string& topic) {
    std::lock_guard lock(topics_mutex_);
    return topics_.erase(topic) > 0;
  }
  bool subscribed(const std::string& topic) const {
    std::lock_guard lock(topics_mutex_);
    return topics_.count(topic) > 0;
  }

  using Clock = std::chrono::steady_clock;

  // When the last complete frame arrived, and when the last write completed (the start
  // of the session until then). Used by heartbeats to find a silent peer.
  Clock::time_point last_receive() const { return Clock::time_point(Clock::duration(last_receive_.load())); }
  Clock::time_point last_send() const { return Clock::time_point(Clock::duration(last_send_.load())); }

 protected:
  Session(std::string peer, std::uint32_t max_payload) : peer_(std::move(peer)), max_payload_(max_payload) {}

  void mark_receive() { last_receive_ = Clock::now().time_since_epoch().count(); }
  void mark_send() { last_send_ = Clock::now().time_since_epoch().count(); }

  std::atomic<std::uint64_t> dropped_events_{0};
  std::atomic<bool> tls_failed_{false};

 private:
  mutable std::mutex topics_mutex_;
  std::set<std::string> topics_;
  std::string peer_;
  std::uint32_t max_payload_;
  std::atomic<Clock::rep> last_receive_{Clock::now().time_since_epoch().count()};
  std::atomic<Clock::rep> last_send_{Clock::now().time_since_epoch().count()};
};

// True for a normal end of the stream: EOF on a socket, a closed pipe on Windows.
inline bool is_end_of_stream(const std::error_code& ec) {
#ifdef _WIN32
  constexpr int kErrorBrokenPipe = 109;   // ERROR_BROKEN_PIPE: the other end closed the pipe
  if (ec.value() == kErrorBrokenPipe && ec.category() == asio::error::get_system_category()) return true;
#endif
  return ec == asio::error::eof || ec == asio::ssl::error::stream_truncated;
}

// A TLS error from OpenSSL (an alert from the peer, a certificate that does not verify).
inline bool is_tls_error(const std::error_code& ec) {
  return ec.category() == asio::error::get_ssl_category() && ec != asio::ssl::error::stream_truncated;
}

template <typename Stream>
class StreamSession final : public Session {
 public:
  StreamSession(Stream stream, std::string peer, std::uint32_t max_payload)
      : Session(std::move(peer), max_payload), stream_(std::move(stream)) {}

  // The underlying stream: use it only on the session's strand.
  Stream& stream() { return stream_; }

  void start(FrameHandler on_frame, CloseHandler on_close) override {
    asio::post(stream_.get_executor(), [self = self_ptr(), f = std::move(on_frame), c = std::move(on_close)]() mutable {
      self->on_frame_ = std::move(f);
      self->on_close_ = std::move(c);
      self->read_header();
    });
  }

  void send_bytes(Buffer bytes, bool close_after) override {
    asio::post(stream_.get_executor(), [self = self_ptr(), bytes = std::move(bytes), close_after]() mutable {
      if (self->closed_) return;
      self->queue_.push_back({std::move(bytes), close_after, {}});
      if (self->queue_.size() == 1) self->write_next();
    });
  }

  void send_event(const std::string& topic, Buffer bytes, EventLimits limits) override {
    asio::post(stream_.get_executor(), [self = self_ptr(), topic, bytes = std::move(bytes), limits]() mutable {
      if (!self->closed_) self->queue_event(std::move(topic), std::move(bytes), limits);
    });
  }

  void close(std::string reason) override {
    asio::post(stream_.get_executor(), [self = self_ptr(), reason = std::move(reason)]() mutable {
      self->do_close(std::move(reason));
    });
  }

  bool is_open() const override { return open_.load(); }

  asio::any_io_executor executor() override { return stream_.get_executor(); }

 private:
  struct Pending {
    Buffer bytes;
    bool close_after;
    std::string topic;   // events only: their topic ("" for other frames)
  };

  // The request_id field of an encoded frame (offset 8, 8 bytes, little-endian): for an
  // event, the drops it reports.
  static std::uint64_t dropped_in(const Buffer& bytes) {
    std::uint64_t id = 0;
    for (int i = 7; i >= 0; --i) id = (id << 8) | (*bytes)[8 + i];
    return id;
  }
  static Buffer with_dropped(const Buffer& bytes, std::uint64_t dropped) {
    auto copy = std::make_shared<std::vector<std::uint8_t>>(*bytes);
    const std::uint64_t id = dropped_in(bytes) + dropped;
    for (int i = 0; i < 8; ++i) (*copy)[8 + i] = static_cast<std::uint8_t>(id >> (8 * i));
    return copy;
  }

  // Strand only. See EventLimits.
  void queue_event(std::string topic, Buffer bytes, EventLimits limits) {
    const std::size_t size = bytes->size();
    while (event_count_ + 1 > limits.max_events || event_bytes_ + size > limits.max_bytes) {
      // The oldest waiting event; queue_.front() is being written whenever the queue is not empty.
      auto it = queue_.begin();
      if (it != queue_.end()) ++it;
      while (it != queue_.end() && it->topic.empty()) ++it;
      if (it == queue_.end()) {   // nothing to drop but the new event itself
        drops_[topic] += 1 + dropped_in(bytes);
        ++dropped_events_;
        return;
      }
      const std::string dropped_topic = it->topic;
      const std::uint64_t lost = 1 + dropped_in(it->bytes);   // it carried earlier drops too
      event_count_ -= 1;
      event_bytes_ -= it->bytes->size();
      it = queue_.erase(it);
      ++dropped_events_;
      // Tell the next waiting event of that topic, or remember it for the next one queued.
      while (it != queue_.end() && it->topic != dropped_topic) ++it;
      if (it != queue_.end()) it->bytes = with_dropped(it->bytes, lost);
      else drops_[dropped_topic] += lost;
    }
    if (const auto d = drops_.find(topic); d != drops_.end()) {
      bytes = with_dropped(bytes, d->second);
      drops_.erase(d);
    }
    event_count_ += 1;
    event_bytes_ += size;
    queue_.push_back({std::move(bytes), false, std::move(topic)});
    if (queue_.size() == 1) write_next();
  }

  std::shared_ptr<StreamSession> self_ptr() {
    return std::static_pointer_cast<StreamSession>(shared_from_this());
  }

  void read_header() {
    asio::async_read(stream_, asio::buffer(header_), [self = self_ptr()](std::error_code ec, std::size_t) {
      if (ec) return self->fail(ec, is_end_of_stream(ec) ? "peer closed the connection" : ec.message());
      if (const auto e = protocol::decode_header(self->header_, self->current_, self->max_payload());
          e != protocol::Error::None)
        return self->do_close(std::string("protocol error: ") + protocol::to_string(e));
      self->body_.resize(self->current_.body_size());
      if (self->body_.empty()) return self->on_body();
      self->read_body();
    });
  }

  void read_body() {
    asio::async_read(stream_, asio::buffer(body_), [self = self_ptr()](std::error_code ec, std::size_t) {
      if (ec) return self->fail(ec, ec.message());
      self->on_body();
    });
  }

  void on_body() {
    protocol::Frame frame;
    if (const auto e = protocol::decode_body(current_, body_, frame); e != protocol::Error::None)
      return do_close(std::string("protocol error: ") + protocol::to_string(e));
    if (body_.capacity() > 64 * 1024) std::vector<std::uint8_t>().swap(body_);   // release large buffers
    mark_receive();
    if (on_frame_) on_frame_(shared_from_this(), std::move(frame));
    if (!closed_) read_header();
  }

  void write_next() {
    // The handler owns a reference to the buffer: do_close may clear the queue while
    // this write is still in flight.
    Buffer bytes = queue_.front().bytes;
    asio::async_write(stream_, asio::buffer(*bytes), [self = self_ptr(), bytes](std::error_code ec, std::size_t) {
      if (self->closed_) return;   // closed meanwhile: queue already cleared
      if (ec) return self->fail(ec, "write failed: " + ec.message());
      self->mark_send();
      const bool close_after = self->queue_.front().close_after;
      if (!self->queue_.front().topic.empty()) {
        self->event_count_ -= 1;
        self->event_bytes_ -= self->queue_.front().bytes->size();
      }
      self->queue_.pop_front();
      if (close_after) return self->do_close("closed by this side after an error reply");
      if (!self->queue_.empty()) self->write_next();
    });
  }

  void fail(const std::error_code& ec, std::string reason) {
    if (is_tls_error(ec)) {
      tls_failed_ = true;
      reason = "TLS: " + reason;
    }
    do_close(std::move(reason));
  }

  void do_close(std::string reason) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    std::error_code ignored;
    // Sockets: shut down first so the peer sees a normal end of stream. Closing with a
    // read still pending makes Windows send a reset instead. A TLS stream closes its
    // socket the same way (without a close_notify: the peer sees a truncated stream,
    // which counts as a normal end, see is_end_of_stream).
    if constexpr (requires { stream_.close(ignored); }) {
      if constexpr (requires { stream_.shutdown(asio::socket_base::shutdown_both, ignored); })
        stream_.shutdown(asio::socket_base::shutdown_both, ignored);
      stream_.close(ignored);
    } else {
      stream_.lowest_layer().shutdown(asio::socket_base::shutdown_both, ignored);
      stream_.lowest_layer().close(ignored);
    }
    queue_.clear();
    on_frame_ = nullptr;
    if (auto cb = std::move(on_close_)) cb(shared_from_this(), reason);
  }

  Stream stream_;
  std::array<std::uint8_t, protocol::kHeaderSize> header_{};
  protocol::Header current_;
  std::vector<std::uint8_t> body_;
  std::deque<Pending> queue_;
  std::size_t event_count_ = 0;   // events in queue_ (strand only)
  std::size_t event_bytes_ = 0;
  std::unordered_map<std::string, std::uint64_t> drops_;   // dropped, not yet reported, per topic
  FrameHandler on_frame_;
  CloseHandler on_close_;
  bool closed_ = false;           // strand only
  std::atomic<bool> open_{true};
};

}  // namespace icp::transport
