// Phase 1, task 4: signature hash of typed methods and the typed-request scanner.

#include "icpservice.h"
#include "rpc/msgpack_scan.hpp"
#include "rpc/signature.hpp"

#include <gtest/gtest.h>
#include <msgpack.hpp>

#include <cstdint>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace icp::rpc;
using Bytes = std::vector<std::uint8_t>;

namespace {

// int Measure(int channel, ref double gain, out string unit)  - report Section 22.5
const icp_param_desc kMeasureParams[] = {
    {"channel", ICP_T_I32, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 0},
    {"gain", ICP_T_F64, nullptr, nullptr, ICP_DIR_INOUT, ICP_PASS_VALUE, 0},
    {"unit", ICP_T_STRING, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0},
};

icp_method_desc measure_desc() {
  icp_method_desc d{};
  d.struct_size = sizeof(icp_method_desc);
  d.method = "Measure";
  d.version = 1;
  d.params = kMeasureParams;
  d.param_count = 3;
  d.result = {"", ICP_T_I32, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
  return d;
}

Bytes bytes_of(const msgpack::sbuffer& b) { return Bytes(b.data(), b.data() + b.size()); }

template <typename T>
Bytes pack(const T& value) {
  msgpack::sbuffer b;
  msgpack::pack(b, value);
  return bytes_of(b);
}

Bytes typed_request(std::uint64_t sig, std::size_t args) {
  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(2);
  pk.pack(std::string("sig"));
  pk.pack(sig);
  pk.pack(std::string("a"));
  pk.pack_array(static_cast<std::uint32_t>(args));
  for (std::size_t i = 0; i < args; ++i) pk.pack(static_cast<int>(i));
  return bytes_of(b);
}

bool skips_exactly(const Bytes& data) {
  std::size_t pos = 0;
  return skip_value(data, pos) && pos == data.size();
}

}  // namespace

// ---- signature ------------------------------------------------------------------

TEST(Signature, Fnv1aKnownVectors) {
  EXPECT_EQ(fnv1a64(""), 0xcbf29ce484222325ull);
  EXPECT_EQ(fnv1a64("a"), 0xaf63dc4c8601ec8cull);
}

TEST(Signature, CanonicalTextAndGoldenHash) {
  // Bindings in other languages may recompute this: the text and value are fixed.
  const auto d = measure_desc();
  EXPECT_EQ(canonical_signature(d), "Measure@1(in i32,inout f64,out string)->i32");
  std::uint64_t hash = 0;
  ASSERT_EQ(icp_method_signature(&d, &hash), ICP_OK);
  EXPECT_EQ(hash, 0x32ca1932fce7092full);
}

TEST(Signature, AllTypeSpellings) {
  const icp_param_desc params[] = {
      {"a", ICP_T_BOOL, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"b", ICP_T_I64, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"c", ICP_T_U64, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"d", ICP_T_BYTES, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_SHARED_BUFFER, 0},
      {"e", ICP_T_ARRAY, nullptr, "array<f64>", ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"f", ICP_T_MAP, nullptr, " map < string , array<i64> > ", ICP_DIR_OUT, ICP_PASS_VALUE, 0},
      {"g", ICP_T_STRUCT, "Point", nullptr, ICP_DIR_INOUT, ICP_PASS_VALUE, 0},
      {"h", ICP_T_OBJECT, "Session", nullptr, ICP_DIR_IN, ICP_PASS_REMOTE_REF, 0},
      {"i", ICP_T_I32, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_CALLBACK, 0},
  };
  auto d = measure_desc();
  d.method = "All";
  d.version = 3;
  d.params = params;
  d.param_count = std::size(params);
  d.result = {nullptr, ICP_T_VOID, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
  EXPECT_EQ(canonical_signature(d),
            "All@3(in bool,in i64,in u64,in bytes shm,in array<f64>,out map<string,array<i64>>,inout struct:Point,"
            "in object:Session ref,in i32 cb)->void");
}

TEST(Signature, NestedTypesGoldenHash) {
  const icp_param_desc params[] = {
      {"a", ICP_T_ARRAY, nullptr, "array<i32>", ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"b", ICP_T_ARRAY, nullptr, "array<array<i32>>", ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"c", ICP_T_ARRAY, nullptr, "array<struct:MoveResult>", ICP_DIR_IN, ICP_PASS_VALUE, 0},
      {"d", ICP_T_MAP, nullptr, "map<string,f64>", ICP_DIR_IN, ICP_PASS_VALUE, 0},
  };
  auto d = measure_desc();
  d.method = "Lists";
  d.params = params;
  d.param_count = std::size(params);
  d.result = {"", ICP_T_BYTES, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
  EXPECT_EQ(canonical_signature(d),
            "Lists@1(in array<i32>,in array<array<i32>>,in array<struct:MoveResult>,in map<string,f64>)->bytes");
  // The same value is checked by the C++ wrapper, C# and Python tests.
  EXPECT_EQ(fnv1a64(canonical_signature(d)), 0xc001b71998440f86ull);
}

TEST(Signature, ParameterNamesDoNotMatter) {
  auto d = measure_desc();
  icp_param_desc renamed[3] = {kMeasureParams[0], kMeasureParams[1], kMeasureParams[2]};
  renamed[1].name = "factor";
  d.params = renamed;
  EXPECT_EQ(describe(d, true).signature, describe(measure_desc(), true).signature);
}

TEST(Signature, EveryOtherChangeChangesTheHash) {
  const auto base = describe(measure_desc(), true).signature;
  auto d = measure_desc();
  d.version = 2;
  EXPECT_NE(describe(d, true).signature, base);

  d = measure_desc();
  d.method = "measure";
  EXPECT_NE(describe(d, true).signature, base);

  icp_param_desc p[3] = {kMeasureParams[0], kMeasureParams[1], kMeasureParams[2]};
  d = measure_desc();
  d.params = p;
  p[1].dir = ICP_DIR_IN;
  EXPECT_NE(describe(d, true).signature, base);
  p[1].dir = ICP_DIR_INOUT;
  p[0].type = ICP_T_I64;
  EXPECT_NE(describe(d, true).signature, base);
  p[0].type = ICP_T_I32;
  d.result.type = ICP_T_I64;
  EXPECT_NE(describe(d, true).signature, base);
}

TEST(Signature, OptionalTrailingParametersKeepTheHash) {
  icp_param_desc p[4] = {kMeasureParams[0], kMeasureParams[1], kMeasureParams[2],
                         {"avg", ICP_T_I32, nullptr, nullptr, ICP_DIR_IN, ICP_PASS_VALUE, 1}};
  auto d = measure_desc();
  d.params = p;
  d.param_count = 4;
  const auto m = describe(d, true);
  EXPECT_EQ(m.signature, describe(measure_desc(), true).signature);
  EXPECT_EQ(m.min_args, 2u);   // channel, gain
  EXPECT_EQ(m.max_args, 3u);   // + avg
}

TEST(Signature, InvalidDescriptionsAreRejected) {
  auto expect_invalid = [](const icp_method_desc& d) {
    EXPECT_THROW(describe(d, false), std::invalid_argument);
    std::uint64_t hash = 1;
    EXPECT_EQ(icp_method_signature(&d, &hash), ICP_ERR_INVALID_ARG);
    EXPECT_EQ(hash, 0u);
    EXPECT_STRNE(icp_last_error(), "");
  };
  auto d = measure_desc();
  d.struct_size = 8;
  expect_invalid(d);

  d = measure_desc();
  d.method = "";
  expect_invalid(d);

  d = measure_desc();
  d.version = 0;
  expect_invalid(d);

  d = measure_desc();
  d.params = nullptr;
  expect_invalid(d);

  icp_param_desc p[3] = {kMeasureParams[0], kMeasureParams[1], kMeasureParams[2]};
  d = measure_desc();
  d.params = p;
  p[0].type = static_cast<icp_type>(42);
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[0].type = ICP_T_VOID;
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[0].type = ICP_T_STRUCT;   // without type_name
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[0].type = ICP_T_ARRAY;    // without type_text
  expect_invalid(d);
  for (const char* bad : {"array", "array<>", "array<void>", "array<f64", "array<f64>>", "map<f64,i32>",
                          "map<string>", "struct:", "i32", "list<i32>", "array<array<array<array<array<array<"
                          "array<array<array<array<array<array<array<array<array<array<array<i32>>>>>>>>>>>>>>>>>"}) {
    p[0].type_text = bad;     // malformed, wrong top-level type, or nested too deep
    expect_invalid(d);
  }
  p[0] = kMeasureParams[0];
  p[0].type = ICP_T_STRUCT;
  p[0].type_name = "Point";
  p[0].type_text = "struct:Other";   // disagrees with type_name
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[0].name = nullptr;
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[0].optional = 1;          // optional, but followed by required parameters
  expect_invalid(d);
  p[0] = kMeasureParams[0];
  p[2].optional = 1;          // optional 'out' parameter
  expect_invalid(d);

  EXPECT_EQ(icp_method_signature(nullptr, nullptr), ICP_ERR_INVALID_ARG);
}

TEST(Signature, RegistrationAcceptsOnlyByValueInPhase1) {
  icp_param_desc p[3] = {kMeasureParams[0], kMeasureParams[1], kMeasureParams[2]};
  auto d = measure_desc();
  d.params = p;
  p[1].pass = ICP_PASS_REMOTE_REF;
  EXPECT_NO_THROW(describe(d, false));   // the hash can be computed
  EXPECT_THROW(describe(d, true), std::invalid_argument);
}

// ---- msgpack scanner --------------------------------------------------------------

TEST(MsgpackScan, SkipsEveryValueKind) {
  EXPECT_TRUE(skips_exactly(pack(0)));
  EXPECT_TRUE(skips_exactly(pack(-1)));
  EXPECT_TRUE(skips_exactly(pack(-100000)));
  EXPECT_TRUE(skips_exactly(pack(0xffffffffffffffffull)));
  EXPECT_TRUE(skips_exactly(pack(INT64_MIN)));
  EXPECT_TRUE(skips_exactly(pack(1.5)));
  EXPECT_TRUE(skips_exactly(pack(1.5f)));
  EXPECT_TRUE(skips_exactly(pack(true)));
  EXPECT_TRUE(skips_exactly(pack(msgpack::type::nil_t())));
  EXPECT_TRUE(skips_exactly(pack(std::string(5, 'x'))));
  EXPECT_TRUE(skips_exactly(pack(std::string(300, 'x'))));
  EXPECT_TRUE(skips_exactly(pack(std::string(70000, 'x'))));
  EXPECT_TRUE(skips_exactly(pack(std::vector<char>(70000, 'b'))));   // bin32
  EXPECT_TRUE(skips_exactly(pack(std::vector<int>(20, 7))));         // array16
  EXPECT_TRUE(skips_exactly(pack(std::vector<int>(70000, 7))));      // array32
  std::map<std::string, std::vector<double>> m{{"a", {1.0, 2.0}}, {"b", {}}};
  EXPECT_TRUE(skips_exactly(pack(m)));

  for (std::uint32_t len : {1u, 2u, 4u, 8u, 16u, 3u, 300u, 70000u}) {   // fixext and ext
    msgpack::sbuffer b;
    msgpack::packer<msgpack::sbuffer> pk(b);
    const std::string data(len, 'e');
    pk.pack_ext(len, 5);
    pk.pack_ext_body(data.data(), len);
    EXPECT_TRUE(skips_exactly(bytes_of(b))) << len;
  }
}

TEST(MsgpackScan, TruncatedValuesAreRejected) {
  std::map<std::string, std::vector<std::string>> m{{"key", {"one", std::string(40, 't')}}, {"k2", {}}};
  const Bytes full = pack(m);
  for (std::size_t cut = 0; cut < full.size(); ++cut) {
    const Bytes part(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(cut));
    std::size_t pos = 0;
    EXPECT_FALSE(skip_value(part, pos)) << "cut at " << cut;
  }
}

TEST(MsgpackScan, DeepNestingAndHugeCountsAreRejected) {
  Bytes deep(100, 0x91);   // 100 nested one-element arrays
  deep.push_back(0x00);
  std::size_t pos = 0;
  EXPECT_FALSE(skip_value(deep, pos));

  const Bytes huge = {0xdd, 0xff, 0xff, 0xff, 0xff, 0x00};   // array32 of 4 billion
  pos = 0;
  EXPECT_FALSE(skip_value(huge, pos));

  const Bytes never_used = {0xc1};
  pos = 0;
  EXPECT_FALSE(skip_value(never_used, pos));
}

TEST(MsgpackScan, RandomInputNeverCrashes) {
  std::mt19937 rng(4);
  for (int i = 0; i < 20000; ++i) {
    Bytes data(rng() % 64);
    for (auto& b : data) b = static_cast<std::uint8_t>(rng());
    std::size_t pos = 0;
    skip_value(data, pos);
    EXPECT_LE(pos, data.size());
    TypedRequest r;
    std::string error;
    scan_typed_request(data, r, error);
  }
}

TEST(MsgpackScan, TypedRequestIsRead) {
  TypedRequest r;
  std::string error;
  ASSERT_TRUE(scan_typed_request(typed_request(0x32ca1932fce7092full, 2), r, error)) << error;
  EXPECT_EQ(r.signature, 0x32ca1932fce7092full);
  EXPECT_EQ(r.arg_count, 2u);

  ASSERT_TRUE(scan_typed_request(typed_request(7, 0), r, error)) << error;
  EXPECT_EQ(r.arg_count, 0u);
}

TEST(MsgpackScan, TypedRequestKeysInAnyOrderAndUnknownKeysSkipped) {
  msgpack::sbuffer b;
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(3);
  pk.pack(std::string("a"));
  pk.pack(std::vector<std::string>{"x", "y", "z"});
  pk.pack(std::string("future"));
  pk.pack(std::map<std::string, int>{{"n", 1}});
  pk.pack(std::string("sig"));
  pk.pack(std::int64_t{42});   // signed but not negative: accepted
  TypedRequest r;
  std::string error;
  ASSERT_TRUE(scan_typed_request(bytes_of(b), r, error)) << error;
  EXPECT_EQ(r.signature, 42u);
  EXPECT_EQ(r.arg_count, 3u);
}

TEST(MsgpackScan, MalformedTypedRequestsAreRejected) {
  auto rejected = [](const Bytes& data) {
    TypedRequest r;
    std::string error;
    const bool ok = scan_typed_request(data, r, error);
    EXPECT_FALSE(error.empty());
    return !ok;
  };
  EXPECT_TRUE(rejected(pack(std::vector<int>{1, 2})));                          // not a map
  EXPECT_TRUE(rejected(pack(std::map<std::string, int>{{"sig", 1}})));          // no "a"
  EXPECT_TRUE(rejected(pack(std::map<std::string, std::vector<int>>{{"a", {}}})));   // no "sig"
  EXPECT_TRUE(rejected(pack(std::map<std::string, int>{{"sig", -1}, {"a", 0}})));    // bad types
  EXPECT_TRUE(rejected(pack(std::map<int, int>{{1, 2}})));                      // key not a string

  Bytes trailing = typed_request(1, 1);
  trailing.push_back(0xc0);
  EXPECT_TRUE(rejected(trailing));

  msgpack::sbuffer b;   // "sig" twice
  msgpack::packer<msgpack::sbuffer> pk(b);
  pk.pack_map(3);
  pk.pack(std::string("sig"));
  pk.pack(1);
  pk.pack(std::string("sig"));
  pk.pack(2);
  pk.pack(std::string("a"));
  pk.pack_array(0);
  EXPECT_TRUE(rejected(bytes_of(b)));
}
