// msgpack_scan.cpp - see msgpack_scan.hpp. Format: github.com/msgpack/msgpack/blob/master/spec.md

#include "rpc/msgpack_scan.hpp"

#include <optional>
#include <string_view>

namespace icp::rpc {

namespace {

using Bytes = std::span<const std::uint8_t>;

// Reads a big-endian unsigned integer of n bytes.
bool read_be(Bytes d, std::size_t& pos, std::size_t n, std::uint64_t& out) {
  if (d.size() - pos < n) return false;
  out = 0;
  for (std::size_t i = 0; i < n; ++i) out = (out << 8) | d[pos + i];
  pos += n;
  return true;
}

bool advance(Bytes d, std::size_t& pos, std::uint64_t n) {
  if (d.size() - pos < n) return false;
  pos += static_cast<std::size_t>(n);
  return true;
}

// Reads a map or array header; 'is_map' tells which one is expected.
std::optional<std::uint64_t> read_container(Bytes d, std::size_t& pos, bool is_map) {
  if (pos >= d.size()) return std::nullopt;
  const std::uint8_t b = d[pos++];
  std::uint64_t n = 0;
  if (is_map) {
    if ((b & 0xf0) == 0x80) return b & 0x0f;
    if (b == 0xde && read_be(d, pos, 2, n)) return n;
    if (b == 0xdf && read_be(d, pos, 4, n)) return n;
  } else {
    if ((b & 0xf0) == 0x90) return b & 0x0f;
    if (b == 0xdc && read_be(d, pos, 2, n)) return n;
    if (b == 0xdd && read_be(d, pos, 4, n)) return n;
  }
  return std::nullopt;
}

std::optional<std::string_view> read_str(Bytes d, std::size_t& pos) {
  if (pos >= d.size()) return std::nullopt;
  const std::uint8_t b = d[pos++];
  std::uint64_t n = 0;
  if ((b & 0xe0) == 0xa0) n = b & 0x1f;
  else if (!((b == 0xd9 && read_be(d, pos, 1, n)) || (b == 0xda && read_be(d, pos, 2, n)) ||
             (b == 0xdb && read_be(d, pos, 4, n))))
    return std::nullopt;
  if (d.size() - pos < n) return std::nullopt;
  std::string_view s(reinterpret_cast<const char*>(d.data() + pos), static_cast<std::size_t>(n));
  pos += static_cast<std::size_t>(n);
  return s;
}

// Non-negative integer in any integer format.
std::optional<std::uint64_t> read_uint(Bytes d, std::size_t& pos) {
  if (pos >= d.size()) return std::nullopt;
  const std::uint8_t b = d[pos++];
  std::uint64_t v = 0;
  if (b <= 0x7f) return b;
  if (b >= 0xcc && b <= 0xcf) {   // uint 8/16/32/64
    if (!read_be(d, pos, std::size_t{1} << (b - 0xcc), v)) return std::nullopt;
    return v;
  }
  if (b >= 0xd0 && b <= 0xd3) {   // int 8/16/32/64: accepted when not negative
    const std::size_t n = std::size_t{1} << (b - 0xd0);
    if (!read_be(d, pos, n, v)) return std::nullopt;
    if (v >> (n * 8 - 1)) return std::nullopt;   // sign bit set
    return v;
  }
  return std::nullopt;
}

}  // namespace

bool skip_value(Bytes d, std::size_t& pos, int max_depth) {
  if (max_depth < 0 || pos >= d.size()) return false;
  const std::uint8_t b = d[pos++];
  std::uint64_t n = 0;

  if (b <= 0x7f || b >= 0xe0) return true;                     // fixint
  if ((b & 0xe0) == 0xa0) return advance(d, pos, b & 0x1f);    // fixstr
  if ((b & 0xf0) == 0x80) n = 2ull * (b & 0x0f);               // fixmap: n pairs
  else if ((b & 0xf0) == 0x90) n = b & 0x0f;                   // fixarray
  else {
    switch (b) {
      case 0xc0: case 0xc2: case 0xc3: return true;            // nil, false, true
      case 0xc4: case 0xd9: return read_be(d, pos, 1, n) && advance(d, pos, n);   // bin8 / str8
      case 0xc5: case 0xda: return read_be(d, pos, 2, n) && advance(d, pos, n);   // bin16 / str16
      case 0xc6: case 0xdb: return read_be(d, pos, 4, n) && advance(d, pos, n);   // bin32 / str32
      case 0xc7: return read_be(d, pos, 1, n) && advance(d, pos, n + 1);          // ext8 (+type)
      case 0xc8: return read_be(d, pos, 2, n) && advance(d, pos, n + 1);          // ext16
      case 0xc9: return read_be(d, pos, 4, n) && advance(d, pos, n + 1);          // ext32
      case 0xca: return advance(d, pos, 4);                                        // float32
      case 0xcb: return advance(d, pos, 8);                                        // float64
      case 0xcc: case 0xd0: return advance(d, pos, 1);
      case 0xcd: case 0xd1: return advance(d, pos, 2);
      case 0xce: case 0xd2: return advance(d, pos, 4);
      case 0xcf: case 0xd3: return advance(d, pos, 8);
      case 0xd4: return advance(d, pos, 2);    // fixext1 (type + data)
      case 0xd5: return advance(d, pos, 3);
      case 0xd6: return advance(d, pos, 5);
      case 0xd7: return advance(d, pos, 9);
      case 0xd8: return advance(d, pos, 17);
      case 0xdc: if (!read_be(d, pos, 2, n)) return false; break;                  // array16
      case 0xdd: if (!read_be(d, pos, 4, n)) return false; break;                  // array32
      case 0xde: if (!read_be(d, pos, 2, n)) return false; n *= 2; break;          // map16
      case 0xdf: if (!read_be(d, pos, 4, n)) return false; n *= 2; break;          // map32
      default: return false;                                   // 0xc1 is never used
    }
  }
  // Containers: every element takes at least one byte, so a huge announced count
  // fails at the end of the data instead of looping for long.
  if (n > d.size() - pos) return false;
  for (std::uint64_t i = 0; i < n; ++i)
    if (!skip_value(d, pos, max_depth - 1)) return false;
  return true;
}

bool scan_typed_request(Bytes d, TypedRequest& out, std::string& error) {
  std::size_t pos = 0;
  const auto pairs = read_container(d, pos, true);
  if (!pairs) {
    error = "typed request must be a MessagePack map { \"sig\": ..., \"a\": [...] }";
    return false;
  }
  bool have_sig = false;
  bool have_args = false;
  for (std::uint64_t i = 0; i < *pairs; ++i) {
    const auto key = read_str(d, pos);
    if (!key) {
      error = "typed request: map keys must be strings";
      return false;
    }
    if (*key == "sig") {
      const auto sig = read_uint(d, pos);
      if (!sig || have_sig) {
        error = "typed request: \"sig\" must be one unsigned integer";
        return false;
      }
      out.signature = *sig;
      have_sig = true;
    } else if (*key == "a") {
      const std::size_t start = pos;
      const auto count = read_container(d, pos, false);
      pos = start;
      if (!count || have_args || !skip_value(d, pos)) {
        error = "typed request: \"a\" must be one array of arguments";
        return false;
      }
      out.arg_count = static_cast<std::size_t>(*count);
      have_args = true;
    } else if (!skip_value(d, pos)) {
      error = "typed request: malformed value for key '" + std::string(*key) + "'";
      return false;
    }
  }
  if (pos != d.size()) {
    error = "typed request: unexpected bytes after the map";
    return false;
  }
  if (!have_sig || !have_args) {
    error = std::string("typed request: missing \"") + (have_sig ? "a" : "sig") + "\"";
    return false;
  }
  return true;
}

}  // namespace icp::rpc
