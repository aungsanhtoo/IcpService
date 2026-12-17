// signature.hpp - typed method descriptions and their signature hash (report 22.3, 22.4).
//
// The hash is FNV-1a (64 bit) over a canonical text of the method:
//
//   Measure@1(in i32,inout f64,out string)->i32
//
//   - method name, '@', version
//   - the parameters in order, each "<dir> <type>[ <pass>]", separated by ','
//       dir:  in | out | inout
//       type: void bool i32 i64 u64 f64 string bytes
//             array<T>  map<K,V>  struct:Name  object:Name   (complete, no spaces:
//             "array<map<string,array<f64>>>", from icp_param_desc.type_text)
//       pass: omitted for by-value, otherwise ref | shm | cb
//   - "->" and the result type (with pass suffix, if not by value)
//
// Parameter names are not part of the hash: renaming a parameter does not break
// callers. Optional parameters are not part of it either, so adding an optional
// parameter at the end keeps older callers working (report 22.7); the server checks
// the argument count instead.
#pragma once

#include "icpservice.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace icp::rpc {

// What the server needs to check a typed request.
struct TypedMethod {
  std::string method;
  std::uint32_t version = 0;
  std::uint64_t signature = 0;
  std::size_t min_args = 0;   // in and in/out parameters that are required
  std::size_t max_args = 0;   // ... plus the optional ones
};

std::uint64_t fnv1a64(std::string_view text) noexcept;

// Canonical text as described above. Throws std::invalid_argument if the description
// is invalid (missing names, values out of range, optional parameter not last, ...).
std::string canonical_signature(const icp_method_desc& desc);

// Validates the description and computes hash and argument counts. With
// for_registration, also rejects what a Phase 1 server cannot serve (passing modes
// other than by value). Throws std::invalid_argument.
TypedMethod describe(const icp_method_desc& desc, bool for_registration);

}  // namespace icp::rpc
