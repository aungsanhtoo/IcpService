// frame.cpp - wire protocol version 1, see frame.hpp.

#include "frame.hpp"

#include <msgpack.hpp>

#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace icp::protocol {

namespace {

// ---- little-endian helpers -----------------------------------------------------

template <typename T>
void put_le(std::uint8_t* p, T value) {
  for (std::size_t i = 0; i < sizeof(T); ++i) p[i] = static_cast<std::uint8_t>(value >> (8 * i));
}

template <typename T>
T get_le(const std::uint8_t* p) {
  T value = 0;
  for (std::size_t i = 0; i < sizeof(T); ++i) value |= static_cast<T>(T{p[i]} << (8 * i));
  return value;
}

// Protocol maps (context, handshake, error) are small. Limits keep a hostile peer from
// declaring huge maps or strings that the decoder would try to allocate.
msgpack::object_handle limited_unpack(const std::uint8_t* data, std::size_t len, std::size_t& offset) {
  static const msgpack::unpack_limit limit(/*array*/ 64, /*map*/ 64, /*str*/ 64 * 1024,
                                           /*bin*/ 64 * 1024, /*ext*/ 64 * 1024, /*depth*/ 4);
  return msgpack::unpack(reinterpret_cast<const char*>(data), len, offset, nullptr, nullptr, limit);
}

msgpack::object_handle limited_unpack(std::span<const std::uint8_t> bytes) {
  std::size_t offset = 0;
  return limited_unpack(bytes.data(), bytes.size(), offset);
}

bool known_type(std::uint8_t t) { return t >= 1 && t <= 7; }

bool has_method(FrameType t) { return t == FrameType::Request || t == FrameType::Event; }

// Rules shared by encode and decode. Returns Error::None if the combination is valid.
Error check_rules(FrameType type, std::uint16_t flags, std::uint64_t request_id,
                  std::string_view method) {
  if (flags & ~FrameFlags::Known) return Error::BadFlags;
  if (flags & FrameFlags::Compressed) return Error::BadFlags;   // not supported in v1
  const bool request = type == FrameType::Request;
  if ((flags & (FrameFlags::NoReply | FrameFlags::Context)) && !request) return Error::BadFlags;

  if (has_method(type)) {
    if (method.empty() || method.size() > kMaxMethodLength) return Error::BadMethod;
    if (method.find('\0') != std::string_view::npos) return Error::BadMethod;
  } else if (!method.empty()) {
    return Error::BadMethod;
  }

  switch (type) {
    case FrameType::Request:
      // A request that expects no reply may use id 0; otherwise the id correlates the reply.
      if (request_id == 0 && !(flags & FrameFlags::NoReply)) return Error::BadRequestId;
      break;
    case FrameType::Response:
    case FrameType::Error:
      if (request_id == 0 && type == FrameType::Response) return Error::BadRequestId;
      break;   // Error with id 0: connection-level error, e.g. failed handshake
    case FrameType::Event:   // request_id: events of the topic dropped before this one
      break;
    case FrameType::Heartbeat:
      if (request_id != 0) return Error::BadRequestId;
      break;
    case FrameType::Cancel:
      if (request_id == 0) return Error::BadRequestId;
      break;
    case FrameType::Handshake:
      break;
  }
  return Error::None;
}

// ---- context block (MessagePack map) --------------------------------------------

void pack_context(msgpack::sbuffer& out, const Context& c) {
  msgpack::packer<msgpack::sbuffer> pk(out);
  const std::uint32_t n = (c.trace.empty() ? 0 : 1) + (c.dl_ms ? 1 : 0) + 1 +
                          (c.origin.empty() ? 0 : 1) + (c.cancel ? 1 : 0);
  pk.pack_map(n);
  if (!c.trace.empty()) { pk.pack(std::string_view("trace")); pk.pack(c.trace); }
  if (c.dl_ms) { pk.pack(std::string_view("dl_ms")); pk.pack(*c.dl_ms); }
  pk.pack(std::string_view("hop")); pk.pack(c.hop);
  if (!c.origin.empty()) { pk.pack(std::string_view("origin")); pk.pack(c.origin); }
  if (c.cancel) { pk.pack(std::string_view("cancel")); pk.pack(*c.cancel); }
}

// Reads one map from data; 'used' receives its length. Unknown keys are ignored so
// later protocol versions can add fields.
bool unpack_context(const std::uint8_t* data, std::size_t len, Context& out, std::size_t& used) {
  std::size_t offset = 0;
  const auto handle = limited_unpack(data, len, offset);
  const msgpack::object& obj = handle.get();
  if (obj.type != msgpack::type::MAP) return false;
  Context c;
  for (std::uint32_t i = 0; i < obj.via.map.size; ++i) {
    const auto& kv = obj.via.map.ptr[i];
    if (kv.key.type != msgpack::type::STR) return false;
    const std::string_view key(kv.key.via.str.ptr, kv.key.via.str.size);
    if (key == "trace") c.trace = kv.val.as<std::string>();
    else if (key == "dl_ms") c.dl_ms = kv.val.as<std::int64_t>();
    else if (key == "hop") c.hop = kv.val.as<std::uint32_t>();
    else if (key == "origin") c.origin = kv.val.as<std::string>();
    else if (key == "cancel") c.cancel = kv.val.as<std::uint64_t>();
  }
  out = std::move(c);
  used = offset;
  return true;
}

// Finds a key in a MessagePack map object, or nullptr.
const msgpack::object* find(const msgpack::object& map, std::string_view key) {
  for (std::uint32_t i = 0; i < map.via.map.size; ++i) {
    const auto& kv = map.via.map.ptr[i];
    if (kv.key.type == msgpack::type::STR &&
        std::string_view(kv.key.via.str.ptr, kv.key.via.str.size) == key)
      return &kv.val;
  }
  return nullptr;
}

}  // namespace

const char* to_string(Error error) noexcept {
  switch (error) {
    case Error::None: return "no error";
    case Error::BadMagic: return "bad magic: not an IcpService peer or stream out of sync";
    case Error::BadVersion: return "unsupported protocol version";
    case Error::BadType: return "unknown frame type";
    case Error::BadFlags: return "unsupported or misplaced frame flag";
    case Error::TooLarge: return "frame payload above the configured maximum";
    case Error::BadMethod: return "missing, unexpected or invalid method name";
    case Error::BadRequestId: return "request id missing or not allowed for this frame type";
    case Error::BadContext: return "malformed context block";
    case Error::BadPayload: return "malformed protocol payload";
    case Error::Truncated: return "frame shorter than its header announces";
  }
  return "unknown error";
}

// ---- encoding --------------------------------------------------------------------

std::vector<std::uint8_t> encode(const Frame& frame, std::uint32_t max_payload) {
  std::uint16_t flags = frame.flags;
  if (frame.context) flags |= FrameFlags::Context;
  if (const Error e = check_rules(frame.type, flags, frame.request_id, frame.method); e != Error::None)
    throw std::invalid_argument(to_string(e));

  msgpack::sbuffer context;
  if (frame.context) pack_context(context, *frame.context);

  const std::size_t payload_len = context.size() + frame.payload.size();
  if (payload_len > max_payload) throw std::invalid_argument(to_string(Error::TooLarge));

  std::vector<std::uint8_t> out(kHeaderSize + frame.method.size() + payload_len);
  std::uint8_t* p = out.data();
  std::memcpy(p, kMagic, 4);
  p[4] = kVersion;
  p[5] = static_cast<std::uint8_t>(frame.type);
  put_le<std::uint16_t>(p + 6, flags);
  put_le<std::uint64_t>(p + 8, frame.request_id);
  put_le<std::uint16_t>(p + 16, static_cast<std::uint16_t>(frame.method.size()));
  put_le<std::uint32_t>(p + 18, static_cast<std::uint32_t>(payload_len));
  p += kHeaderSize;
  p = std::copy(frame.method.begin(), frame.method.end(), p);
  if (context.size()) p = std::copy_n(reinterpret_cast<const std::uint8_t*>(context.data()), context.size(), p);
  std::copy(frame.payload.begin(), frame.payload.end(), p);
  return out;
}

// ---- decoding --------------------------------------------------------------------

Error decode_header(std::span<const std::uint8_t> bytes, Header& out,
                    std::uint32_t max_payload) noexcept {
  if (bytes.size() < kHeaderSize) return Error::Truncated;
  const std::uint8_t* p = bytes.data();
  if (std::memcmp(p, kMagic, 4) != 0) return Error::BadMagic;
  if (p[4] != kVersion) return Error::BadVersion;
  if (!known_type(p[5])) return Error::BadType;

  Header h;
  h.type = static_cast<FrameType>(p[5]);
  h.flags = get_le<std::uint16_t>(p + 6);
  h.request_id = get_le<std::uint64_t>(p + 8);
  h.method_len = get_le<std::uint16_t>(p + 16);
  h.payload_len = get_le<std::uint32_t>(p + 18);

  if (h.payload_len > max_payload) return Error::TooLarge;
  if (h.method_len > kMaxMethodLength) return Error::BadMethod;
  if (has_method(h.type) != (h.method_len > 0)) return Error::BadMethod;
  // Method content is checked in decode_body; check the rest with a placeholder name.
  if (const Error e = check_rules(h.type, h.flags, h.request_id,
                                  h.method_len ? std::string_view("m") : std::string_view());
      e != Error::None)
    return e;
  out = h;
  return Error::None;
}

Error decode_body(const Header& header, std::span<const std::uint8_t> body, Frame& out) noexcept {
  try {
    if (body.size() < header.body_size()) return Error::Truncated;
    Frame f;
    f.type = header.type;
    f.flags = header.flags & ~FrameFlags::Context;
    f.request_id = header.request_id;
    f.method.assign(reinterpret_cast<const char*>(body.data()), header.method_len);
    if (f.method.find('\0') != std::string::npos) return Error::BadMethod;

    const std::uint8_t* payload = body.data() + header.method_len;
    std::size_t remaining = header.payload_len;
    if (header.flags & FrameFlags::Context) {
      Context c;
      std::size_t used = 0;
      try {
        if (!unpack_context(payload, remaining, c, used)) return Error::BadContext;
      } catch (const std::exception&) {
        return Error::BadContext;   // truncated or wrong value types
      }
      f.context = std::move(c);
      payload += used;
      remaining -= used;
    }
    f.payload.assign(payload, payload + remaining);
    out = std::move(f);
    return Error::None;
  } catch (...) {
    return Error::BadPayload;   // allocation failure
  }
}

Error decode(std::span<const std::uint8_t> bytes, Frame& out, std::uint32_t max_payload) noexcept {
  Header h;
  if (const Error e = decode_header(bytes, h, max_payload); e != Error::None) return e;
  const auto body = bytes.subspan(kHeaderSize);
  if (body.size() != h.body_size()) return Error::Truncated;
  return decode_body(h, body, out);
}

// ---- protocol payloads -------------------------------------------------------------

std::vector<std::uint8_t> encode_hello(const Hello& hello) {
  msgpack::sbuffer buf;
  msgpack::packer<msgpack::sbuffer> pk(buf);
  pk.pack_map(3 + (hello.heartbeat_ms ? 1 : 0) + (hello.cancel ? 1 : 0) + (hello.client_id ? 1 : 0) +
              (hello.events ? 1 : 0));
  pk.pack(std::string_view("v")); pk.pack(hello.version);
  pk.pack(std::string_view("token")); pk.pack(hello.token);
  pk.pack(std::string_view("name")); pk.pack(hello.name);
  if (hello.heartbeat_ms) {
    pk.pack(std::string_view("hb")); pk.pack(hello.heartbeat_ms);
  }
  if (hello.cancel) {
    pk.pack(std::string_view("cancel")); pk.pack(true);
  }
  if (hello.client_id) {
    pk.pack(std::string_view("cid")); pk.pack(hello.client_id);
  }
  if (hello.events) {
    pk.pack(std::string_view("ev")); pk.pack(true);
  }
  return {buf.data(), buf.data() + buf.size()};
}

Error decode_hello(std::span<const std::uint8_t> payload, Hello& out) noexcept {
  try {
    const auto handle = limited_unpack(payload);
    const msgpack::object& obj = handle.get();
    if (obj.type != msgpack::type::MAP) return Error::BadPayload;
    const auto* v = find(obj, "v");
    if (!v) return Error::BadPayload;
    Hello h;
    h.version = v->as<std::uint32_t>();
    if (const auto* t = find(obj, "token")) h.token = t->as<std::string>();
    if (const auto* n = find(obj, "name")) h.name = n->as<std::string>();
    if (const auto* hb = find(obj, "hb")) h.heartbeat_ms = hb->as<std::uint32_t>();
    if (const auto* c = find(obj, "cancel")) h.cancel = c->type == msgpack::type::BOOLEAN && c->via.boolean;
    if (const auto* c = find(obj, "cid"); c && c->type == msgpack::type::POSITIVE_INTEGER) h.client_id = c->via.u64;
    if (const auto* e = find(obj, "ev")) h.events = e->type == msgpack::type::BOOLEAN && e->via.boolean;
    out = std::move(h);
    return Error::None;
  } catch (...) {
    return Error::BadPayload;
  }
}

std::vector<std::uint8_t> encode_error(const ErrorInfo& info) {
  msgpack::sbuffer buf;
  msgpack::packer<msgpack::sbuffer> pk(buf);
  pk.pack_map(info.chain.empty() ? 2 : 3);
  pk.pack(std::string_view("code")); pk.pack(info.code);
  pk.pack(std::string_view("msg")); pk.pack(info.message);
  if (!info.chain.empty()) {
    pk.pack(std::string_view("chain")); pk.pack(info.chain);
  }
  return {buf.data(), buf.data() + buf.size()};
}

Error decode_error(std::span<const std::uint8_t> payload, ErrorInfo& out) noexcept {
  try {
    const auto handle = limited_unpack(payload);
    const msgpack::object& obj = handle.get();
    if (obj.type != msgpack::type::MAP) return Error::BadPayload;
    const auto* code = find(obj, "code");
    const auto* msg = find(obj, "msg");
    if (!code || !msg) return Error::BadPayload;
    ErrorInfo info{code->as<int>(), msg->as<std::string>(), {}};
    if (const auto* chain = find(obj, "chain")) info.chain = chain->as<std::vector<std::string>>();
    out = std::move(info);
    return Error::None;
  } catch (...) {
    return Error::BadPayload;
  }
}

}  // namespace icp::protocol
