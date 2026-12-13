// msgpack_scan.hpp - checks the layout of a typed request without decoding it.
//
// A typed request is the MessagePack map { "sig": <uint>, "a": [ args ] } (report 22.4).
// The server only needs the hash and the argument count, so the scanner walks the
// bytes without allocating: a hostile payload cannot make it allocate memory, and a
// 64 MB argument costs one pass over the bytes. Unknown keys are skipped, so later
// versions can add fields.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace icp::rpc {

struct TypedRequest {
  std::uint64_t signature = 0;
  std::size_t arg_count = 0;
};

// Returns false and an explanation if the payload is not a valid typed request.
bool scan_typed_request(std::span<const std::uint8_t> payload, TypedRequest& out, std::string& error);

// Skips one complete MessagePack value starting at 'pos' (nesting up to 'max_depth').
// Returns false if the value is malformed or truncated. Exposed for tests.
bool skip_value(std::span<const std::uint8_t> data, std::size_t& pos, int max_depth = 64);

}  // namespace icp::rpc
