// frame.hpp - wire protocol version 1 (Analysis Report Section 5.1, context block 25.5).
//
// A frame is a fixed 22-byte header, the UTF-8 method name, then the payload:
//
//   offset size field
//        0    4 magic        bytes 'I' 'C' 'P' '1'
//        4    1 version      1
//        5    1 type         FrameType
//        6    2 flags        FrameFlags
//        8    8 request_id   correlation id chosen by the caller; for events: the number
//                           of earlier events of this topic dropped (Phase 4), else 0
//       16    2 method_len   length of the method name (0 for responses)
//       18    4 payload_len  bytes after the method name, context block included
//       22    n method
//     22+n    m payload      [context block if flag set] + serialized data
//
// Integers are little-endian. The transport reads exactly kHeaderSize bytes, calls
// decode_header, reads method_len + payload_len more bytes and calls decode_body.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace icp::protocol {

inline constexpr std::uint8_t kMagic[4] = {'I', 'C', 'P', '1'};
inline constexpr std::uint8_t kVersion = 1;
inline constexpr std::size_t kHeaderSize = 22;
inline constexpr std::size_t kMaxMethodLength = 1024;
inline constexpr std::uint32_t kDefaultMaxPayload = 64u * 1024 * 1024;   // 64 MB

enum class FrameType : std::uint8_t {
  Request = 1,
  Response = 2,
  Error = 3,
  Event = 4,       // one-way. Server to client (Phase 4): method = topic, request_id = events
                   // of the topic dropped before this one; only to clients that announced "ev"
  Heartbeat = 5,
  Handshake = 6,
  Cancel = 7,      // client to server: stop request 'request_id' (Phase 3); only to servers
                   // that announced "cancel" in their handshake reply
};

namespace FrameFlags {
inline constexpr std::uint16_t Compressed = 1u << 0;   // reserved: not supported in v1
inline constexpr std::uint16_t NoReply = 1u << 1;      // request expects no response
inline constexpr std::uint16_t Context = 1u << 2;      // context block before the payload
inline constexpr std::uint16_t Known = Compressed | NoReply | Context;
}  // namespace FrameFlags

// Call-chaining context (Section 25.5). Every request carries one since Phase 3 task 4
// (a call outside any handler starts a chain); see rpc/call_context.hpp.
// Encoded as a self-delimiting MessagePack map; only the fields that are set.
struct Context {
  std::string trace;                    // "trace": trace id from the first call
  std::optional<std::int64_t> dl_ms;    // "dl_ms": remaining deadline in ms
  std::uint32_t hop = 0;                // "hop":   depth in the chain
  std::string origin;                   // "origin": original caller identity
  std::optional<std::uint64_t> cancel;  // "cancel": cancellation group id

  bool operator==(const Context&) const = default;
};

struct Header {
  FrameType type = FrameType::Request;
  std::uint16_t flags = 0;
  std::uint64_t request_id = 0;
  std::uint16_t method_len = 0;
  std::uint32_t payload_len = 0;

  std::size_t body_size() const { return std::size_t{method_len} + payload_len; }
};

struct Frame {
  FrameType type = FrameType::Request;
  std::uint16_t flags = 0;               // NoReply only; Context is set from 'context'
  std::uint64_t request_id = 0;
  std::string method;
  std::optional<Context> context;
  std::vector<std::uint8_t> payload;

  bool operator==(const Frame&) const = default;
};

enum class Error {
  None = 0,
  BadMagic,       // not an IcpService peer, or stream out of sync
  BadVersion,     // protocol version other than 1
  BadType,        // unknown frame type
  BadFlags,       // unsupported flag (compression) or flag not allowed for this type
  TooLarge,       // payload above the configured maximum
  BadMethod,      // missing, unexpected, too long or containing NUL
  BadRequestId,   // 0 where an id is required, or set on an event or heartbeat
  BadContext,     // context block is not a valid MessagePack map
  BadPayload,     // handshake or error payload malformed
  Truncated,      // fewer bytes than the header announces
};

const char* to_string(Error error) noexcept;

// ---- encoding ----------------------------------------------------------------

// Encodes a complete frame. Throws std::invalid_argument if the frame breaks a rule
// (the same rules decode checks), so invalid frames are never sent.
std::vector<std::uint8_t> encode(const Frame& frame,
                                 std::uint32_t max_payload = kDefaultMaxPayload);

// ---- decoding ----------------------------------------------------------------

// Decodes and validates the 22-byte header.
Error decode_header(std::span<const std::uint8_t> bytes, Header& out,
                    std::uint32_t max_payload = kDefaultMaxPayload) noexcept;

// Decodes the body (method + payload) that follows a valid header.
Error decode_body(const Header& header, std::span<const std::uint8_t> body,
                  Frame& out) noexcept;

// Header and body in one buffer (tests and tools).
Error decode(std::span<const std::uint8_t> bytes, Frame& out,
             std::uint32_t max_payload = kDefaultMaxPayload) noexcept;

// ---- payloads defined by the protocol itself -----------------------------------

// Handshake request from client: { "v": 1, "token": "...", "name": "...", "hb": 3000 }
// ("hb" optional).
// The server replies with a Handshake frame { "v": 1 } or an Error frame.
struct Hello {
  std::uint32_t version = kVersion;
  std::string token;
  std::string name;
  // Client only: the silence in ms after which the client gives up on the connection
  // (heartbeat timeout); 0 = no heartbeats. The server then closes the connection after
  // the same silence from the client. Sent as "hb" only when not 0; peers that do not
  // know the key ignore it.
  std::uint32_t heartbeat_ms = 0;
  // Server only: the server understands Cancel frames. Sent as "cancel": true only when
  // set; a client sends Cancel frames only to a server that announced it, because older
  // peers close the connection on an unknown frame type.
  bool cancel = false;
  // Client only: identifies the client across its connections and reconnects, so the
  // server keeps the remote objects leased to it while it reconnects (Phase 3, task 6).
  // Sent as "cid" only when not 0; 0 = the objects are leased to this connection alone.
  std::uint64_t client_id = 0;
  // Client only: the client understands Event frames from the server and may subscribe
  // to topics (Phase 4). Sent as "ev": true only when set; a server sends Event frames
  // only to clients that announced it.
  bool events = false;

  bool operator==(const Hello&) const = default;
};

// Error frame payload: { "code": <icp_status>, "msg": "..." }.
struct ErrorInfo {
  int code = 0;
  std::string message;
  // Optional "chain": the methods an error from a handler came through, outermost
  // first (call chaining, Phase 3). Older peers ignore it.
  std::vector<std::string> chain;

  bool operator==(const ErrorInfo&) const = default;
};

std::vector<std::uint8_t> encode_hello(const Hello& hello);
Error decode_hello(std::span<const std::uint8_t> payload, Hello& out) noexcept;

std::vector<std::uint8_t> encode_error(const ErrorInfo& info);
Error decode_error(std::span<const std::uint8_t> payload, ErrorInfo& out) noexcept;

}  // namespace icp::protocol
