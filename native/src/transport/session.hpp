// session.hpp - one connection: frame read loop, write queue, close (report Section 5).
//
// All work of a session runs on its strand (the executor of its stream), so reads,
// writes and close never race. send() and close() may be called from any thread.
// Session is the interface used by servers and clients; StreamSession implements it
// for any Asio stream (TCP socket, Windows named pipe).
#pragma once

#include "protocol/frame.hpp"

#include <asio/any_io_executor.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/socket_base.hpp>
#include <asio/write.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <string>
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

  using Clock = std::chrono::steady_clock;

  // When the last complete frame arrived, and when the last write completed (the start
  // of the session until then). Used by heartbeats to find a silent peer.
  Clock::time_point last_receive() const { return Clock::time_point(Clock::duration(last_receive_.load())); }
  Clock::time_point last_send() const { return Clock::time_point(Clock::duration(last_send_.load())); }

 protected:
  Session(std::string peer, std::uint32_t max_payload) : peer_(std::move(peer)), max_payload_(max_payload) {}

  void mark_receive() { last_receive_ = Clock::now().time_since_epoch().count(); }
  void mark_send() { last_send_ = Clock::now().time_since_epoch().count(); }

 private:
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
  return ec == asio::error::eof;
}

template <typename Stream>
class StreamSession final : public Session {
 public:
  StreamSession(Stream stream, std::string peer, std::uint32_t max_payload)
      : Session(std::move(peer), max_payload), stream_(std::move(stream)) {}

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
      self->queue_.push_back({std::move(bytes), close_after});
      if (self->queue_.size() == 1) self->write_next();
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
  };

  std::shared_ptr<StreamSession> self_ptr() {
    return std::static_pointer_cast<StreamSession>(shared_from_this());
  }

  void read_header() {
    asio::async_read(stream_, asio::buffer(header_), [self = self_ptr()](std::error_code ec, std::size_t) {
      if (ec) return self->do_close(is_end_of_stream(ec) ? "peer closed the connection" : ec.message());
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
      if (ec) return self->do_close(ec.message());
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
      if (ec) return self->do_close("write failed: " + ec.message());
      self->mark_send();
      const bool close_after = self->queue_.front().close_after;
      self->queue_.pop_front();
      if (close_after) return self->do_close("closed by this side after an error reply");
      if (!self->queue_.empty()) self->write_next();
    });
  }

  void do_close(std::string reason) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    std::error_code ignored;
    // Sockets: shut down first so the peer sees a normal end of stream. Closing with a
    // read still pending makes Windows send a reset instead.
    if constexpr (requires { stream_.shutdown(asio::socket_base::shutdown_both, ignored); })
      stream_.shutdown(asio::socket_base::shutdown_both, ignored);
    stream_.close(ignored);
    queue_.clear();
    on_frame_ = nullptr;
    if (auto cb = std::move(on_close_)) cb(shared_from_this(), reason);
  }

  Stream stream_;
  std::array<std::uint8_t, protocol::kHeaderSize> header_{};
  protocol::Header current_;
  std::vector<std::uint8_t> body_;
  std::deque<Pending> queue_;
  FrameHandler on_frame_;
  CloseHandler on_close_;
  bool closed_ = false;           // strand only
  std::atomic<bool> open_{true};
};

}  // namespace icp::transport
