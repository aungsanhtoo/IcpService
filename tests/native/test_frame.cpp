// Phase 1, task 2: wire protocol version 1 (frame.hpp).

#include "protocol/frame.hpp"

#include <gtest/gtest.h>

#include <random>
#include <stdexcept>
#include <vector>

using namespace icp::protocol;
using Bytes = std::vector<std::uint8_t>;

namespace {

Frame request(std::uint64_t id, std::string method, Bytes payload) {
  Frame f;
  f.type = FrameType::Request;
  f.request_id = id;
  f.method = std::move(method);
  f.payload = std::move(payload);
  return f;
}

Frame round_trip(const Frame& f) {
  const Bytes wire = encode(f);
  Frame out;
  EXPECT_EQ(decode(wire, out), Error::None);
  return out;
}

}  // namespace

// ---- exact bytes on the wire --------------------------------------------------------

TEST(Frame, GoldenBytesOfARequest) {
  // Request #1 "Add" with MessagePack [2, 3]. Other implementations must produce these bytes.
  const Bytes expected = {
      'I', 'C', 'P', '1',                                // magic
      0x01,                                              // version
      0x01,                                              // type: request
      0x00, 0x00,                                        // flags
      0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,    // request_id = 1
      0x03, 0x00,                                        // method_len = 3
      0x03, 0x00, 0x00, 0x00,                            // payload_len = 3
      'A', 'd', 'd',                                     // method
      0x92, 0x02, 0x03,                                  // payload: [2, 3]
  };
  EXPECT_EQ(encode(request(1, "Add", {0x92, 0x02, 0x03})), expected);
}

TEST(Frame, IntegersAreLittleEndian) {
  const Bytes wire = encode(request(0x0102030405060708ull, "M", Bytes(0x1234, 0)));
  EXPECT_EQ(wire[8], 0x08);
  EXPECT_EQ(wire[15], 0x01);
  EXPECT_EQ(wire[18], 0x34);
  EXPECT_EQ(wire[19], 0x12);
}

// ---- round trips ------------------------------------------------------------------

TEST(Frame, RequestRoundTrip) {
  const Frame f = request(42, "Measure", {1, 2, 3, 4});
  EXPECT_EQ(round_trip(f), f);
}

TEST(Frame, EveryFrameTypeRoundTrips) {
  Frame response;
  response.type = FrameType::Response;
  response.request_id = 7;
  response.payload = {0xc0};

  Frame error;
  error.type = FrameType::Error;
  error.request_id = 7;
  error.payload = encode_error({5, "boom", {}});

  Frame event;
  event.type = FrameType::Event;
  event.method = "Progress";
  event.payload = {0x01};

  Frame heartbeat;
  heartbeat.type = FrameType::Heartbeat;

  Frame handshake;
  handshake.type = FrameType::Handshake;
  handshake.payload = encode_hello({1, "secret", "pc-a/ui"});

  Frame one_way = request(0, "Log", {0xa1, 'x'});
  one_way.flags = FrameFlags::NoReply;

  for (const Frame& f : {response, error, event, heartbeat, handshake, one_way})
    EXPECT_EQ(round_trip(f), f) << "type " << int(f.type);
}

TEST(Frame, UnicodeMethodNamesAreKept) {
  const Frame f = request(3, "Messen_\xC3\xBC", {});   // "Messen_ü" in UTF-8
  EXPECT_EQ(round_trip(f).method, f.method);
}

TEST(Frame, EmptyPayloadIsAllowed) {
  const Frame f = request(3, "Ping", {});
  EXPECT_EQ(encode(f).size(), kHeaderSize + 4);
  EXPECT_EQ(round_trip(f), f);
}

// ---- context block (call chaining) -------------------------------------------------

TEST(Frame, ContextBlockRoundTripsAndIsCountedInPayloadLen) {
  Frame f = request(9, "Inspect", {0x93, 1, 2, 3});
  f.context = Context{"7f3a9c", 1450, 2, "pc-a/ui", 17};
  const Bytes wire = encode(f);

  Header h;
  ASSERT_EQ(decode_header(wire, h), Error::None);
  EXPECT_TRUE(h.flags & FrameFlags::Context);
  EXPECT_GT(h.payload_len, f.payload.size());          // context included in payload_len
  EXPECT_EQ(wire.size(), kHeaderSize + h.body_size());  // framing needs only the header

  const Frame out = round_trip(f);
  EXPECT_EQ(out, f);
  EXPECT_EQ(out.payload, f.payload);                    // context split off again
}

TEST(Frame, ContextWithOnlyRequiredFields) {
  Frame f = request(9, "Inspect", {});
  f.context = Context{};
  EXPECT_EQ(round_trip(f), f);
}

TEST(Frame, ContextUnknownKeysAreIgnored) {
  // A later protocol version may add fields: { "hop": 1, "future": true }.
  Frame f = request(9, "Inspect", {0x01});
  Bytes wire = encode(f);
  const Bytes context = {0x82, 0xa3, 'h', 'o', 'p', 0x01, 0xa6, 'f', 'u', 't', 'u', 'r', 'e', 0xc3};
  wire.insert(wire.begin() + kHeaderSize + 7, context.begin(), context.end());
  wire[6] |= FrameFlags::Context;
  wire[18] = static_cast<std::uint8_t>(1 + context.size());

  Frame out;
  ASSERT_EQ(decode(wire, out), Error::None);
  ASSERT_TRUE(out.context);
  EXPECT_EQ(out.context->hop, 1u);
  EXPECT_EQ(out.payload, Bytes{0x01});
}

TEST(Frame, MalformedContextIsRejected) {
  Frame f = request(9, "Inspect", {});
  Bytes wire = encode(f);
  wire[6] |= FrameFlags::Context;    // flag set, but the payload is not a map
  wire.push_back(0x05);
  wire[18] = 1;
  Frame out;
  EXPECT_EQ(decode(wire, out), Error::BadContext);
}

// ---- header validation -------------------------------------------------------------

TEST(FrameErrors, BadMagicVersionAndType) {
  const Bytes good = encode(request(1, "Add", {}));
  Frame out;

  Bytes b = good; b[0] = 'X';
  EXPECT_EQ(decode(b, out), Error::BadMagic);
  b = good; b[4] = 2;
  EXPECT_EQ(decode(b, out), Error::BadVersion);
  b = good; b[5] = 0;
  EXPECT_EQ(decode(b, out), Error::BadType);
  b = good; b[5] = 8;   // 7 is Cancel (Phase 3)
  EXPECT_EQ(decode(b, out), Error::BadType);
}

TEST(FrameErrors, FlagRules) {
  Frame out;
  Bytes b = encode(request(1, "Add", {}));
  b[6] = FrameFlags::Compressed;
  EXPECT_EQ(decode(b, out), Error::BadFlags);   // compression is not supported in v1
  b[6] = 0x80;
  EXPECT_EQ(decode(b, out), Error::BadFlags);   // reserved bit

  Frame response;
  response.type = FrameType::Response;
  response.request_id = 1;
  b = encode(response);
  b[6] = FrameFlags::NoReply;
  EXPECT_EQ(decode(b, out), Error::BadFlags);   // no-reply only on requests
}

TEST(FrameErrors, MethodRules) {
  Frame out;
  Frame response;
  response.type = FrameType::Response;
  response.request_id = 1;
  Bytes b = encode(response);
  b[16] = 1;                                   // a response carrying a method name
  b.push_back('x');
  EXPECT_EQ(decode(b, out), Error::BadMethod);

  b = encode(request(1, "A", {}));
  b[16] = 0; b.pop_back();                     // a request without a method
  EXPECT_EQ(decode(b, out), Error::BadMethod);

  b = encode(request(1, "A", {}));
  b[kHeaderSize] = '\0';                       // NUL inside the name
  EXPECT_EQ(decode(b, out), Error::BadMethod);

  EXPECT_THROW(encode(request(1, std::string(kMaxMethodLength + 1, 'm'), {})), std::invalid_argument);
}

TEST(FrameErrors, RequestIdRules) {
  EXPECT_THROW(encode(request(0, "Add", {})), std::invalid_argument);   // id needed for a reply
  Frame heartbeat;
  heartbeat.type = FrameType::Heartbeat;
  heartbeat.request_id = 5;
  EXPECT_THROW(encode(heartbeat), std::invalid_argument);              // heartbeats have id 0
  // An event's id is the number of earlier events of its topic that were dropped (Phase 4).
  Frame event;
  event.type = FrameType::Event;
  event.method = "Tick";
  event.request_id = 5;
  Frame out;
  ASSERT_EQ(decode(encode(event), out), Error::None);
  EXPECT_EQ(out.request_id, 5u);
}

TEST(FrameErrors, OversizePayloadIsRejectedFromTheHeaderAlone) {
  const Bytes wire = encode(request(1, "Big", Bytes(1000, 0)));
  Header h;
  EXPECT_EQ(decode_header(wire, h, /*max_payload*/ 999), Error::TooLarge);
  EXPECT_THROW(encode(request(1, "Big", Bytes(1000, 0)), 999), std::invalid_argument);
}

TEST(FrameErrors, TruncatedInput) {
  const Bytes wire = encode(request(1, "Add", {1, 2, 3}));
  Frame out;
  for (std::size_t n = 0; n < wire.size(); ++n)
    EXPECT_EQ(decode(std::span(wire).first(n), out), Error::Truncated) << n;
}

TEST(FrameErrors, RandomBytesNeverCrash) {
  // Garbage from a wrong peer must give an error, never an exception or a crash.
  std::mt19937 rng(12345);
  Frame out;
  int accepted = 0;
  for (int i = 0; i < 20000; ++i) {
    Bytes b(kHeaderSize + rng() % 64);
    for (auto& x : b) x = static_cast<std::uint8_t>(rng());
    if (i % 2) std::copy(std::begin(kMagic), std::end(kMagic), b.begin());   // get past magic
    if (i % 4 == 1) b[4] = kVersion;
    if (decode(b, out) == Error::None) ++accepted;
  }
  SUCCEED() << accepted << " random frames happened to be valid";
}

TEST(FrameErrors, RandomContextBytesNeverCrash) {
  std::mt19937 rng(777);
  for (int i = 0; i < 20000; ++i) {
    Bytes body = {'M'};
    const std::size_t n = rng() % 48;
    for (std::size_t k = 0; k < n; ++k) body.push_back(static_cast<std::uint8_t>(rng()));
    if (n && i % 2) body[1] = static_cast<std::uint8_t>(0x80 | (rng() % 16));   // fixmap header
    Header h;
    h.type = FrameType::Request;
    h.flags = FrameFlags::Context;
    h.request_id = 1;
    h.method_len = 1;
    h.payload_len = static_cast<std::uint32_t>(n);
    Frame out;
    const Error e = decode_body(h, body, out);
    EXPECT_TRUE(e == Error::None || e == Error::BadContext);
  }
}

// ---- protocol payloads ---------------------------------------------------------------

TEST(Payloads, HelloRoundTrip) {
  const Hello h{1, "secret", "pc-a/ui"};
  Hello out;
  ASSERT_EQ(decode_hello(encode_hello(h), out), Error::None);
  EXPECT_EQ(out, h);
}

TEST(Payloads, HelloEventsKey) {
  Hello h{1, "", "sub"};
  h.events = true;
  Hello out;
  ASSERT_EQ(decode_hello(encode_hello(h), out), Error::None);
  EXPECT_TRUE(out.events);
  ASSERT_EQ(decode_hello(encode_hello(Hello{1, "", "old"}), out), Error::None);
  EXPECT_FALSE(out.events);   // not sent: an older client
}

TEST(Payloads, ErrorRoundTrip) {
  const ErrorInfo e{5, "model not loaded", {}};
  ErrorInfo out;
  ASSERT_EQ(decode_error(encode_error(e), out), Error::None);
  EXPECT_EQ(out, e);
}

TEST(Payloads, MalformedPayloadsAreRejected) {
  Hello hello;
  ErrorInfo info;
  EXPECT_EQ(decode_hello(Bytes{0x01}, hello), Error::BadPayload);          // not a map
  EXPECT_EQ(decode_hello(Bytes{0x80}, hello), Error::BadPayload);          // map without "v"
  EXPECT_EQ(decode_hello(Bytes{}, hello), Error::BadPayload);              // empty
  EXPECT_EQ(decode_error(Bytes{0x81, 0xa4, 'c', 'o', 'd', 'e', 0x05}, info), Error::BadPayload);
  // A map that claims 2^32 - 1 entries must fail without allocating them.
  EXPECT_EQ(decode_hello(Bytes{0xdf, 0xff, 0xff, 0xff, 0xff}, hello), Error::BadPayload);
}
