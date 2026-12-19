// icp.hpp - header-only C++ wrapper over the C interface (report Sections 8.1, 21, 22, 24).
//
// Exceptions are used only on the C++ side; nothing but C types crosses the DLL
// boundary, so the application may use another compiler than the DLL. Needs
// msgpack-cxx (header-only) for packing values.
//
// Level 3, one-line calls through the process-wide connection pool:
//
//   int sum = icp::call<int>("tcp://127.0.0.1:5555", "Add", 2, 3);
//   icp::serve("Add", [](int a, int b) { return a + b; });
//   icp::listen("tcp://127.0.0.1:5555");
//
// Typed methods with in, out and in/out parameters (copy-in, copy-out, report 22):
//
//   // shared by caller and server
//   inline const icp::Method<int(int, icp::InOut<double>, icp::Out<std::string>)>
//       Measure{"Measure", 1, {"channel", "gain", "unit"}};
//
//   icp::serve(Measure, [](int channel, double& gain, std::string& unit) { ...; return 0; });
//   int code = Measure.call(peer, 1, gain, unit);   // gain and unit written after return
//   auto measure = Measure.bind(peer);              // or a callable bound to the peer
//
// Asynchronous calls return a std::future; errors are thrown by future.get():
//
//   std::future<int> sum = icp::call_async<int>(peer, "Add", 2, 3);
//   auto reply = Measure.call_async(peer, 1, 2.0);  // in and in/out values only:
//   auto [code, gain, unit] = reply.get();           // result, then in/out and out values
//
// Asynchronous handlers answer later, from any thread; the worker is free meanwhile:
//
//   icp::serve_async("Add", [](icp::Respond<int> respond, int a, int b) { respond(a + b); });
//   icp::serve_async(Measure, [](icp::Respond<std::tuple<int, double, std::string>> respond,
//                                int channel, double gain) { respond({channel * 10, gain, "mV"}); });
//
// Level 2 objects (icp::Client, icp::Server) give control over connections, tokens
// and threads; they release their handles in the destructor.
//
// Wire conventions:
//   dynamic call (icp::call, Server::on with a plain function):
//       request  MessagePack array of the arguments    reply  the result value
//   typed call (icp::Method):
//       request  { "sig": hash, "a": [in and in/out] }  reply  { "r": result, "o": [out and in/out] }
#pragma once

#include "icpservice.h"

#include <msgpack.hpp>

#include <atomic>
#include <optional>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <cstdio>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace icp {

using bytes = std::vector<std::uint8_t>;

inline constexpr int kDefaultCallTimeoutMs = 5000;
inline constexpr int kDefaultConnectTimeoutMs = 3000;

inline std::string version() { return icp_version(); }
inline std::string last_error() { return icp_last_error(); }

// ---- errors ------------------------------------------------------------------------

// Any failure; status() is the icp_status code (ICP_ERR_TIMEOUT, ICP_ERR_NOT_FOUND, ...).
class error : public std::runtime_error {
 public:
  error(int status, const std::string& message) : std::runtime_error(message), status_(status) {}
  int status() const noexcept { return status_; }

 private:
  int status_;
};

// The remote handler reported an error (ICP_ERR_REMOTE); what() is its text. A C++
// handler that throws any std::exception sends its what() this way.
class remote_error : public error {
 public:
  explicit remote_error(const std::string& message) : error(ICP_ERR_REMOTE, message) {}
};

namespace detail {

[[noreturn]] inline void throw_status(int status, std::string message) {
  if (message.empty()) message = "icpservice error " + std::to_string(status);
  if (status == ICP_ERR_REMOTE) throw remote_error(message);
  throw error(status, message);
}

inline void check(int status) {
  if (status != ICP_OK) throw_status(status, icp_last_error());
}

}  // namespace detail

// ---- MessagePack helpers -------------------------------------------------------------

template <typename T>
bytes pack(const T& value) {
  msgpack::sbuffer buffer;
  msgpack::pack(buffer, value);
  const auto* p = reinterpret_cast<const std::uint8_t*>(buffer.data());
  return bytes(p, p + buffer.size());
}

// The arguments as one MessagePack array (request of a dynamic call).
template <typename... A>
bytes pack_args(const A&... args) {
  msgpack::sbuffer buffer;
  msgpack::packer<msgpack::sbuffer> pk(buffer);
  pk.pack_array(static_cast<std::uint32_t>(sizeof...(A)));
  (pk.pack(args), ...);
  const auto* p = reinterpret_cast<const std::uint8_t*>(buffer.data());
  return bytes(p, p + buffer.size());
}

// Reads one value; throws icp::error(ICP_ERR_PROTOCOL) if the bytes do not hold a T.
template <typename T>
T unpack(std::span<const std::uint8_t> data) {
  try {
    const auto handle = msgpack::unpack(reinterpret_cast<const char*>(data.data()), data.size());
    return handle.get().as<T>();
  } catch (const std::exception& ex) {
    throw error(ICP_ERR_PROTOCOL, std::string("cannot read the reply: ") + ex.what());
  }
}

// ---- struct names for typed methods --------------------------------------------------

// A struct used in an icp::Method needs a name that is the same in every language:
//   struct MoveResult { int code; double position; MSGPACK_DEFINE(code, position) };
//   ICP_STRUCT_NAME(MoveResult, "MoveResult");     // at global scope
template <typename T>
struct type_name;

#define ICP_STRUCT_NAME(Type, Name)                 \
  template <>                                       \
  struct icp::type_name<Type> {                     \
    static constexpr const char* value = Name;      \
  }

// Parameter directions of an icp::Method; plain types are 'in'.
template <typename T>
struct InOut {};
template <typename T>
struct Out {};

namespace detail {

// ---- type mapping (C++ type -> icp_type) ----------------------------------------------

template <typename T, typename = void>
struct has_type_name : std::false_type {};
template <typename T>
struct has_type_name<T, std::void_t<decltype(type_name<T>::value)>> : std::true_type {};

template <typename T>
struct is_vector : std::false_type {};
template <typename T, typename A>
struct is_vector<std::vector<T, A>> : std::true_type {};

template <typename T>
struct is_map : std::false_type {};
template <typename K, typename V, typename C, typename A>
struct is_map<std::map<K, V, C, A>> : std::true_type {};
template <typename K, typename V, typename H, typename E, typename A>
struct is_map<std::unordered_map<K, V, H, E, A>> : std::true_type {};

// std::vector<uint8_t> and std::vector<char> travel as MessagePack bin: bytes, not arrays.
template <typename T>
inline constexpr bool is_bytes_v = std::is_same_v<T, bytes> || std::is_same_v<T, std::vector<char>>;

template <typename T>
constexpr icp_type icp_type_of() {
  using U = std::remove_cvref_t<T>;
  if constexpr (std::is_void_v<U>) return ICP_T_VOID;
  else if constexpr (std::is_same_v<U, bool>) return ICP_T_BOOL;
  else if constexpr (std::is_integral_v<U>) {
    if constexpr (std::is_signed_v<U>) return sizeof(U) <= 4 ? ICP_T_I32 : ICP_T_I64;
    else return sizeof(U) <= 2 ? ICP_T_I32 : sizeof(U) <= 4 ? ICP_T_I64 : ICP_T_U64;
  } else if constexpr (std::is_floating_point_v<U>) return ICP_T_F64;
  else if constexpr (std::is_same_v<U, std::string>) return ICP_T_STRING;
  else if constexpr (is_bytes_v<U>) return ICP_T_BYTES;
  else if constexpr (is_vector<U>::value) return ICP_T_ARRAY;
  else if constexpr (is_map<U>::value) return ICP_T_MAP;
  else {
    static_assert(has_type_name<U>::value,
                  "a struct used in icp::Method needs a name: ICP_STRUCT_NAME(Type, \"Name\")");
    return ICP_T_STRUCT;
  }
}

// Full wire type of T (icp_param_desc.type_text): "f64", "array<struct:Point>",
// "map<string,array<i64>>".
template <typename T>
std::string type_text() {
  using U = std::remove_cvref_t<T>;
  if constexpr (std::is_void_v<U>) {
    return "void";
  } else if constexpr (is_vector<U>::value && !is_bytes_v<U>) {
    return "array<" + type_text<typename U::value_type>() + ">";
  } else if constexpr (is_map<U>::value) {
    return "map<" + type_text<typename U::key_type>() + "," + type_text<typename U::mapped_type>() + ">";
  } else if constexpr (icp_type_of<U>() == ICP_T_STRUCT) {
    return std::string("struct:") + type_name<U>::value;
  } else {
    constexpr icp_type t = icp_type_of<U>();
    return t == ICP_T_BOOL ? "bool" : t == ICP_T_I32 ? "i32" : t == ICP_T_I64 ? "i64" : t == ICP_T_U64 ? "u64"
         : t == ICP_T_F64 ? "f64" : t == ICP_T_STRING ? "string" : "bytes";
  }
}

// Fills type, type_name and type_text; 'text' keeps the type text alive.
template <typename T>
void describe_type(icp_param_desc& d, std::string& text) {
  using U = std::remove_cvref_t<T>;
  d.type = icp_type_of<U>();
  d.type_name = nullptr;
  d.type_text = nullptr;
  if constexpr (!std::is_void_v<U>) {
    text = type_text<U>();
    d.type_text = text.c_str();
    if constexpr (has_type_name<U>::value) d.type_name = type_name<U>::value;
  }
}

// ---- parameters of a typed method -----------------------------------------------------

template <typename P>
struct param {
  static_assert(!std::is_reference_v<P>, "use icp::InOut<T> or icp::Out<T> instead of references");
  using value = P;
  using handler_arg = P;        // the handler receives a copy
  using caller_arg = const P&;  // the caller passes a value
  static constexpr icp_param_dir dir = ICP_DIR_IN;
};
template <typename T>
struct param<InOut<T>> {
  using value = T;
  using handler_arg = T&;   // the handler reads and changes it
  using caller_arg = T&;    // written back after the call
  static constexpr icp_param_dir dir = ICP_DIR_INOUT;
};
template <typename T>
struct param<Out<T>> {
  using value = T;
  using handler_arg = T&;   // the handler writes it
  using caller_arg = T&;    // written after the call
  static constexpr icp_param_dir dir = ICP_DIR_OUT;
};

// ---- function signatures of handlers ---------------------------------------------------

template <typename T>
struct fn_traits : fn_traits<decltype(&std::remove_cvref_t<T>::operator())> {};
template <typename R, typename... A>
struct fn_traits<R(A...)> {
  using signature = R(A...);
};
template <typename R, typename... A>
struct fn_traits<R (*)(A...)> : fn_traits<R(A...)> {};
template <typename R, typename... A>
struct fn_traits<R (*)(A...) noexcept> : fn_traits<R(A...)> {};
template <typename C, typename R, typename... A>
struct fn_traits<R (C::*)(A...)> : fn_traits<R(A...)> {};
template <typename C, typename R, typename... A>
struct fn_traits<R (C::*)(A...) const> : fn_traits<R(A...)> {};
template <typename C, typename R, typename... A>
struct fn_traits<R (C::*)(A...) noexcept> : fn_traits<R(A...)> {};
template <typename C, typename R, typename... A>
struct fn_traits<R (C::*)(A...) const noexcept> : fn_traits<R(A...)> {};

// ---- MessagePack access ----------------------------------------------------------------

inline msgpack::object_handle parse(std::span<const std::uint8_t> data) {
  return msgpack::unpack(reinterpret_cast<const char*>(data.data()), data.size());
}

inline void pack_key(msgpack::packer<msgpack::sbuffer>& pk, std::string_view key) {
  pk.pack_str(static_cast<std::uint32_t>(key.size()));
  pk.pack_str_body(key.data(), static_cast<std::uint32_t>(key.size()));
}

inline bytes take(const msgpack::sbuffer& buffer) {
  const auto* p = reinterpret_cast<const std::uint8_t*>(buffer.data());
  return bytes(p, p + buffer.size());
}

// The value of 'key' in a MessagePack map, or nullptr.
inline const msgpack::object* find_key(const msgpack::object& map, std::string_view key) {
  if (map.type != msgpack::type::MAP) return nullptr;
  for (std::uint32_t i = 0; i < map.via.map.size; ++i) {
    const auto& kv = map.via.map.ptr[i];
    if (kv.key.type == msgpack::type::STR && std::string_view(kv.key.via.str.ptr, kv.key.via.str.size) == key)
      return &kv.val;
  }
  return nullptr;
}

template <typename T>
void convert(const msgpack::object& o, T& out, const std::string& what) {
  try {
    o.convert(out);
  } catch (const std::exception&) {
    throw error(ICP_ERR_INVALID_ARG, what + " has the wrong type");
  }
}

// ---- handlers ---------------------------------------------------------------------------

}  // namespace detail

// ---- replies of asynchronous handlers -----------------------------------------------------------

// A reply finished later, from any thread (icp_reply_defer). Copies share it; the first
// set() or fail() sends it, later ones throw icp::error(ICP_ERR_STATE). If the last copy is
// destroyed unfinished, the caller gets a remote error instead of waiting for its timeout.
class Reply {
 public:
  Reply() = default;
  explicit Reply(icp_reply* deferred) : s_(std::make_shared<Shared>(deferred)) {}

  void set(std::span<const std::uint8_t> data) const {
    icp_reply* h = take();
    const int status = icp_reply_set(h, data.data(), data.size());
    if (status != ICP_OK) {   // e.g. too large: the handle is still ours
      const std::string message = icp_last_error();
      icp_reply_error(h, message.c_str());
      detail::throw_status(status, message);
    }
  }
  void fail(const std::string& message) const { icp_reply_error(take(), message.c_str()); }

  // Sends the error unless the reply was finished; never throws.
  void try_fail(const std::string& message) const noexcept {
    if (icp_reply* h = s_ ? s_->h.exchange(nullptr) : nullptr) icp_reply_error(h, message.c_str());
  }
  bool finished() const { return !s_ || !s_->h.load(); }
  // The deferred handle while unfinished (objects in a result are exported through it).
  icp_reply* pending() const { return s_ ? s_->h.load() : nullptr; }

 private:
  struct Shared {
    explicit Shared(icp_reply* r) : h(r) {}
    ~Shared() {
      if (icp_reply* r = h.exchange(nullptr)) icp_reply_error(r, "the handler did not finish its reply");
    }
    std::atomic<icp_reply*> h;
  };
  icp_reply* take() const {
    icp_reply* h = s_ ? s_->h.exchange(nullptr) : nullptr;
    if (!h) throw error(ICP_ERR_STATE, "the reply was already sent");
    return h;
  }
  std::shared_ptr<Shared> s_;
};

namespace detail {

// Remote objects (Phase 3, task 6). Where a reply came from, so that an icp::Ref read from
// it calls back to the same place; and the reply being encoded, so that an icp::Object
// in a result is exported through it.
struct RefTarget {
  std::string peer;              // one-line calls through the pool
  icp_client* client = nullptr;  // or a client handle (which must outlive its refs)
  int timeout_ms = kDefaultCallTimeoutMs;
};
inline thread_local const RefTarget* ref_target = nullptr;
inline thread_local icp_reply* export_reply = nullptr;

struct TargetScope {
  explicit TargetScope(const RefTarget* t) : previous(ref_target) { ref_target = t; }
  ~TargetScope() { ref_target = previous; }
  TargetScope(const TargetScope&) = delete;
  TargetScope& operator=(const TargetScope&) = delete;
  const RefTarget* previous;
};
struct ExportScope {
  explicit ExportScope(icp_reply* r) : previous(export_reply) { export_reply = r; }
  ~ExportScope() { export_reply = previous; }
  ExportScope(const ExportScope&) = delete;
  ExportScope& operator=(const ExportScope&) = delete;
  icp_reply* previous;
};

}  // namespace detail

// The reply of an asynchronous handler with a result of type T: respond(value), or
// respond.fail("text"). For a typed method T is its async_result: the result and the
// in/out and out values, as Method::call_async returns them.
template <typename T>
class Respond {
 public:
  Respond(Reply reply, std::function<bytes(T&&)> encode) : reply_(std::move(reply)), encode_(std::move(encode)) {}
  void operator()(T value) const {
    bytes data;
    {
      detail::ExportScope exporting(reply_.pending());
      data = encode_(std::move(value));
    }
    reply_.set(data);
  }
  void fail(const std::string& message) const { reply_.fail(message); }
  // Fails with the exception's text (what() of a std::exception).
  void fail(std::exception_ptr ex) const { reply_.fail(describe(ex)); }
  const Reply& reply() const { return reply_; }

  static std::string describe(std::exception_ptr ex) {
    try {
      std::rethrow_exception(ex);
    } catch (const std::exception& e) {
      return e.what();
    } catch (...) {
      return "unknown C++ exception";
    }
  }

 private:
  Reply reply_;
  std::function<bytes(T&&)> encode_;
};

template <>
class Respond<void> {
 public:
  Respond(Reply reply, std::function<bytes()> encode) : reply_(std::move(reply)), encode_(std::move(encode)) {}
  void operator()() const { reply_.set(encode_()); }
  void fail(const std::string& message) const { reply_.fail(message); }
  void fail(std::exception_ptr ex) const { reply_.fail(Respond<int>::describe(ex)); }
  const Reply& reply() const { return reply_; }

 private:
  Reply reply_;
  std::function<bytes()> encode_;
};

namespace detail {

template <typename T>
struct is_respond : std::false_type {};
template <typename T>
struct is_respond<Respond<T>> : std::true_type {
  using value_type = T;
};

// Defers 'reply' and returns the deferred handle as a Reply.
inline Reply defer(icp_reply* reply) {
  icp_reply* deferred = nullptr;
  check(icp_reply_defer(reply, &deferred));
  return Reply(deferred);
}

struct Handler {
  virtual ~Handler() = default;
  virtual void handle(std::span<const std::uint8_t> request, icp_reply* reply) = 0;
};

inline void set_reply(icp_reply* reply, const bytes& data) { check(icp_reply_set(reply, data.data(), data.size())); }

// The C handler for every C++ handler: exceptions become the caller's remote_error.
inline int invoke_handler(const std::uint8_t* req, std::size_t len, icp_reply* reply, void* user_data) noexcept {
  try {
    static_cast<Handler*>(user_data)->handle({req, len}, reply);
  } catch (const std::exception& ex) {
    icp_reply_error(reply, ex.what());
  } catch (...) {
    icp_reply_error(reply, "unknown C++ exception in handler");
  }
  return ICP_OK;
}

class RawHandler final : public Handler {
 public:
  using Fn = std::function<bytes(std::span<const std::uint8_t>)>;
  explicit RawHandler(Fn fn) : fn_(std::move(fn)) {}
  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override { set_reply(reply, fn_(request)); }

 private:
  Fn fn_;
};

// Plain function: arguments from a MessagePack array, result as one value.
template <typename F, typename Sig = typename fn_traits<F>::signature>
class DynamicHandler;

template <typename F, typename R, typename... A>
class DynamicHandler<F, R(A...)> final : public Handler {
 public:
  DynamicHandler(std::string method, F fn) : method_(std::move(method)), fn_(std::move(fn)) {}

  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override {
    std::tuple<std::decay_t<A>...> args;
    if constexpr (sizeof...(A) > 0) {
      msgpack::object_handle handle;
      try {
        handle = parse(request);
      } catch (const std::exception&) {
        throw error(ICP_ERR_INVALID_ARG, "'" + method_ + "': request is not MessagePack");
      }
      const msgpack::object& o = handle.get();
      if (o.type != msgpack::type::ARRAY || o.via.array.size != sizeof...(A))
        throw error(ICP_ERR_INVALID_ARG, "'" + method_ + "' expects " + std::to_string(sizeof...(A)) +
                                             " argument(s) in a MessagePack array");
      read_args(o, args, std::index_sequence_for<A...>{});
    }
    if constexpr (std::is_void_v<R>) {
      std::apply(fn_, std::move(args));
      set_reply(reply, {});
    } else {
      ExportScope exporting(reply);
      set_reply(reply, pack(std::apply(fn_, std::move(args))));
    }
  }

 private:
  template <typename Tuple, std::size_t... I>
  void read_args(const msgpack::object& o, Tuple& args, std::index_sequence<I...>) {
    (convert(o.via.array.ptr[I], std::get<I>(args), "'" + method_ + "' argument " + std::to_string(I + 1)), ...);
  }

  std::string method_;
  F fn_;
};

// Runs an asynchronous handler: a synchronous exception before it finished the reply
// becomes the caller's remote error.
template <typename Fn>
void run_async(const Reply& reply, Fn&& fn) {
  try {
    fn();
  } catch (const std::exception& ex) {
    reply.try_fail(ex.what());
  } catch (...) {
    reply.try_fail("unknown C++ exception in handler");
  }
}

class AsyncRawHandler final : public Handler {
 public:
  using Fn = std::function<void(std::span<const std::uint8_t>, Reply)>;
  explicit AsyncRawHandler(Fn fn) : fn_(std::move(fn)) {}
  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override {
    Reply later = defer(reply);
    run_async(later, [&] { fn_(request, later); });
  }

 private:
  Fn fn_;
};

// Plain function answered later: void(icp::Respond<R>, A...).
template <typename F, typename Sig = typename fn_traits<F>::signature>
class AsyncDynamicHandler;

template <typename F, typename Ret, typename First, typename... A>
class AsyncDynamicHandler<F, Ret(First, A...)> final : public Handler {
  using RespondT = std::decay_t<First>;
  static_assert(is_respond<RespondT>::value, "the first parameter of an asynchronous handler is icp::Respond<R>");

 public:
  AsyncDynamicHandler(std::string method, F fn) : method_(std::move(method)), fn_(std::move(fn)) {}

  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override {
    // Arguments are checked before the reply is deferred: errors go back at once.
    std::tuple<std::decay_t<A>...> args;
    if constexpr (sizeof...(A) > 0) read(request, args);
    Reply later = defer(reply);
    run_async(later, [&] { std::apply(fn_, std::tuple_cat(std::make_tuple(make_respond(later)), std::move(args))); });
  }

 private:
  static RespondT make_respond(const Reply& later) {
    using T = typename is_respond<RespondT>::value_type;
    if constexpr (std::is_void_v<T>) return RespondT(later, [] { return bytes{}; });
    else return RespondT(later, [](T&& value) { return pack(value); });
  }

  template <typename Tuple>
  void read(std::span<const std::uint8_t> request, Tuple& args) {
    msgpack::object_handle handle;
    try {
      handle = parse(request);
    } catch (const std::exception&) {
      throw error(ICP_ERR_INVALID_ARG, "'" + method_ + "': request is not MessagePack");
    }
    const msgpack::object& o = handle.get();
    if (o.type != msgpack::type::ARRAY || o.via.array.size != sizeof...(A))
      throw error(ICP_ERR_INVALID_ARG, "'" + method_ + "' expects " + std::to_string(sizeof...(A)) +
                                           " argument(s) in a MessagePack array");
    read_args(o, args, std::index_sequence_for<A...>{});
  }

  template <typename Tuple, std::size_t... I>
  void read_args(const msgpack::object& o, Tuple& args, std::index_sequence<I...>) {
    (convert(o.via.array.ptr[I], std::get<I>(args), "'" + method_ + "' argument " + std::to_string(I + 1)), ...);
  }

  std::string method_;
  F fn_;
};

}  // namespace detail

// The certificate of this side of a tls:// connection (Phase 5; see icp_tls_config): PEM
// files of the CA, this side's certificate and key, and optionally the key's password, the
// CA's revocation list, and the peers' names, separated by ';'. A server admits only clients
// named in 'peers' (empty: any certificate of the CA); a client accepts only a server named
// in 'peers' (empty: the host of the endpoint). tools/icpcert.py makes the files.
struct Tls {
  std::string ca;
  std::string cert;
  std::string key;
  std::string password = {};
  std::string crl = {};
  std::string peers = {};

  // The C struct; valid while this object lives.
  icp_tls_config c_config() const {
    auto opt = [](const std::string& s) { return s.empty() ? nullptr : s.c_str(); };
    icp_tls_config c{};
    c.struct_size = sizeof(icp_tls_config);
    c.ca_file = ca.c_str();
    c.cert_file = cert.c_str();
    c.key_file = key.c_str();
    c.key_password = opt(password);
    c.crl_file = opt(crl);
    c.peers = opt(peers);
    return c;
  }
};

class Client;
class Subscription;

namespace detail {

// An asynchronous call in flight: the promise and how to decode the reply. Owned by
// the DLL callback, which runs exactly once when the call was started.
template <typename T, typename Decode>
struct AsyncCall {
  std::promise<T> promise;
  Decode decode;
  std::function<void(std::future<T>)> then;   // call_then: runs with the ready future

  static void on_result(int status, const std::uint8_t* data, std::size_t len, void* user_data) noexcept {
    std::unique_ptr<AsyncCall> self(static_cast<AsyncCall*>(user_data));
    try {
      if (status != ICP_OK) throw_status(status, icp_last_error());
      const std::span<const std::uint8_t> reply(data, len);
      if constexpr (std::is_void_v<T>) {
        self->decode(reply);
        self->promise.set_value();
      } else {
        self->promise.set_value(self->decode(reply));
      }
    } catch (...) {
      self->promise.set_exception(std::current_exception());
    }
    if (self->then) {
      try {
        self->then(self->promise.get_future());
      } catch (...) {
        // A continuation reports its own errors; nothing may escape into the DLL.
      }
    }
  }
};

// Like start_async, but runs 'then' with the ready future on a DLL callback thread
// (also when the call cannot start: then on the calling thread).
template <typename T, typename Decode, typename Start>
void start_then(Decode decode, std::function<void(std::future<T>)> then, Start&& start) {
  std::unique_ptr<AsyncCall<T, Decode>> call(
      new AsyncCall<T, Decode>{std::promise<T>(), std::move(decode), std::move(then)});
  const int status = start(&AsyncCall<T, Decode>::on_result, static_cast<void*>(call.get()));
  if (status == ICP_OK) {
    call.release();
    return;
  }
  try {
    throw_status(status, icp_last_error());
  } catch (...) {
    call->promise.set_exception(std::current_exception());
  }
  call->then(call->promise.get_future());
}

// Starts an asynchronous call: start(callback, user_data) calls icp_*_async. Every error,
// also one that stops the call from starting, comes from future.get().
template <typename T, typename Decode, typename Start>
std::future<T> start_async(Decode decode, Start&& start) {
  std::unique_ptr<AsyncCall<T, Decode>> call(new AsyncCall<T, Decode>{std::promise<T>(), std::move(decode), {}});
  std::future<T> future = call->promise.get_future();
  const int status = start(&AsyncCall<T, Decode>::on_result, static_cast<void*>(call.get()));
  if (status == ICP_OK) {
    call.release();   // the callback owns it now
  } else {
    try {
      throw_status(status, icp_last_error());
    } catch (...) {
      call->promise.set_exception(std::current_exception());
    }
  }
  return future;
}

template <typename R>
auto unpack_as(RefTarget target = {}) {
  return [target = std::move(target)]([[maybe_unused]] std::span<const std::uint8_t> reply) -> R {
    if constexpr (!std::is_void_v<R>) {
      TargetScope from(&target);
      return unpack<R>(reply);
    }
  };
}

inline auto copy_bytes() {
  return [](std::span<const std::uint8_t> reply) { return bytes(reply.begin(), reply.end()); };
}

}  // namespace detail

// ---- level 3: one-line calls ----------------------------------------------------------------

// Raw call through the connection pool: request and reply bytes as they are.
inline bytes call_raw(const std::string& peer, const std::string& method, std::span<const std::uint8_t> request,
                      int timeout_ms = kDefaultCallTimeoutMs) {
  bytes result;
  const int status = icp_call(
      peer.c_str(), method.c_str(), request.data(), request.size(), timeout_ms,
      [](int st, const std::uint8_t* data, std::size_t len, void* user_data) {
        if (st == ICP_OK && data) static_cast<bytes*>(user_data)->assign(data, data + len);
      },
      &result);
  detail::check(status);
  return result;
}

// Dynamic call: icp::call<int>("tcp://pc-b:5555", "Add", 2, 3).
template <typename R = void, typename... A>
R call(const std::string& peer, const std::string& method, const A&... args) {
  const bytes reply = call_raw(peer, method, pack_args(args...));
  if constexpr (!std::is_void_v<R>) {
    const detail::RefTarget target{peer};
    detail::TargetScope from(&target);
    return unpack<R>(reply);
  }
}

// Asynchronous raw call through the connection pool.
inline std::future<bytes> call_raw_async(const std::string& peer, const std::string& method,
                                         std::span<const std::uint8_t> request,
                                         int timeout_ms = kDefaultCallTimeoutMs) {
  return detail::start_async<bytes>(detail::copy_bytes(), [&](icp_result_cb cb, void* user_data) {
    return icp_call_async(peer.c_str(), method.c_str(), request.data(), request.size(), timeout_ms, cb, user_data);
  });
}

// Asynchronous dynamic call: std::future<int> sum = icp::call_async<int>(peer, "Add", 2, 3).
template <typename R = void, typename... A>
std::future<R> call_async(const std::string& peer, const std::string& method, const A&... args) {
  const bytes request = pack_args(args...);
  return detail::start_async<R>(detail::unpack_as<R>({peer}), [&](icp_result_cb cb, void* user_data) {
    return icp_call_async(peer.c_str(), method.c_str(), request.data(), request.size(), kDefaultCallTimeoutMs, cb,
                          user_data);
  });
}

// Asynchronous call with a continuation instead of a future to wait on: 'then' runs with
// the ready future on a DLL callback thread. The way an asynchronous handler calls on:
//   icp::call_then<int>(peer, "Add", [respond](std::future<int> f) { respond(f.get() * 2); }, 2, 3);
template <typename R = void, typename Then, typename... A>
void call_then(const std::string& peer, const std::string& method, Then then, const A&... args) {
  const bytes request = pack_args(args...);
  detail::start_then<R>(detail::unpack_as<R>({peer}), std::function<void(std::future<R>)>(std::move(then)),
                        [&](icp_result_cb cb, void* user_data) {
                          return icp_call_async(peer.c_str(), method.c_str(), request.data(), request.size(),
                                                kDefaultCallTimeoutMs, cb, user_data);
                        });
}

// A peer with a fixed timeout: auto dev = icp::proxy("tcp://pc-b:5555"); dev.call<int>("Add", 2, 3).
class Proxy {
 public:
  explicit Proxy(std::string peer, int timeout_ms = kDefaultCallTimeoutMs)
      : peer_(std::move(peer)), timeout_ms_(timeout_ms) {}

  template <typename R = void, typename... A>
  R call(const std::string& method, const A&... args) const {
    const bytes reply = call_raw(peer_, method, pack_args(args...), timeout_ms_);
    if constexpr (!std::is_void_v<R>) {
      const detail::RefTarget target{peer_, nullptr, timeout_ms_};
      detail::TargetScope from(&target);
      return unpack<R>(reply);
    }
  }

  template <typename R = void, typename... A>
  std::future<R> call_async(const std::string& method, const A&... args) const {
    const bytes request = pack_args(args...);
    return detail::start_async<R>(detail::unpack_as<R>({peer_, nullptr, timeout_ms_}), [&](icp_result_cb cb, void* user_data) {
      return icp_call_async(peer_.c_str(), method.c_str(), request.data(), request.size(), timeout_ms_, cb, user_data);
    });
  }

  const std::string& peer() const { return peer_; }
  int timeout_ms() const { return timeout_ms_; }

 private:
  std::string peer_;
  int timeout_ms_;
};

inline Proxy proxy(std::string peer, int timeout_ms = kDefaultCallTimeoutMs) {
  return Proxy(std::move(peer), timeout_ms);
}

// ---- level 2: client --------------------------------------------------------------------------

// A subscription made with Client::subscribe; unsubscribes when destroyed (or with
// reset()). Movable, not copyable. Must not outlive its client.
class Subscription {
 public:
  using Fn = std::function<void(std::span<const std::uint8_t>, std::uint64_t dropped)>;

  Subscription() = default;
  ~Subscription() { reset(); }
  Subscription(Subscription&& other) noexcept
      : client_(std::exchange(other.client_, nullptr)), topic_(std::move(other.topic_)), fn_(std::move(other.fn_)) {}
  Subscription& operator=(Subscription&& other) noexcept {
    if (this != &other) {
      reset();
      client_ = std::exchange(other.client_, nullptr);
      topic_ = std::move(other.topic_);
      fn_ = std::move(other.fn_);
    }
    return *this;
  }
  Subscription(const Subscription&) = delete;
  Subscription& operator=(const Subscription&) = delete;

  // Unsubscribes now; when it returns the callback no longer runs (unless called from it).
  void reset() noexcept {
    if (client_) icp_client_unsubscribe(client_, topic_.c_str());
    client_ = nullptr;
    fn_.reset();
  }
  explicit operator bool() const { return client_ != nullptr; }
  const std::string& topic() const { return topic_; }

 private:
  friend class Client;
  Subscription(icp_client* client, std::string topic, Fn fn)
      : topic_(std::move(topic)), fn_(std::make_unique<Fn>(std::move(fn))) {
    detail::check(icp_client_subscribe(client, topic_.c_str(), &Subscription::on_event, fn_.get()));
    client_ = client;
  }
  static void on_event(const char*, const std::uint8_t* data, std::size_t len, std::uint64_t dropped, void* user) {
    try {
      (*static_cast<Fn*>(user))({data, len}, dropped);
    } catch (...) {   // nowhere to report it: the event is skipped
    }
  }

  icp_client* client_ = nullptr;
  std::string topic_;
  std::unique_ptr<Fn> fn_;
};

class Client {
 public:
  explicit Client(const std::string& endpoint, const std::string& token = {},
                  int connect_timeout_ms = kDefaultConnectTimeoutMs) {
    detail::check(icp_client_connect(endpoint.c_str(), token.c_str(), connect_timeout_ms, &h_));
  }
  // A tls:// endpoint, with this side's certificate (Phase 5). Throws icp::error with
  // status AUTH when the server's certificate is not accepted or it refuses this one.
  Client(const std::string& endpoint, const Tls& tls, const std::string& token = {},
         int connect_timeout_ms = kDefaultConnectTimeoutMs) {
    const icp_tls_config c = tls.c_config();
    detail::check(icp_client_connect_tls(endpoint.c_str(), &c, token.c_str(), connect_timeout_ms, &h_));
  }
  ~Client() { icp_client_destroy(h_); }

  Client(Client&& other) noexcept : h_(std::exchange(other.h_, nullptr)), timeout_ms_(other.timeout_ms_) {}
  Client& operator=(Client&& other) noexcept {
    if (this != &other) {
      icp_client_destroy(h_);
      h_ = std::exchange(other.h_, nullptr);
      timeout_ms_ = other.timeout_ms_;
    }
    return *this;
  }
  Client(const Client&) = delete;
  Client& operator=(const Client&) = delete;

  // Timeout of the calls made through this object (default 5 s; negative: no limit).
  void set_timeout(int timeout_ms) { timeout_ms_ = timeout_ms; }
  int timeout_ms() const { return timeout_ms_; }

  bytes call_raw(const std::string& method, std::span<const std::uint8_t> request) const {
    std::uint8_t* out = nullptr;
    std::size_t len = 0;
    detail::check(icp_client_call(h_, method.c_str(), request.data(), request.size(), &out, &len, timeout_ms_));
    bytes result(out, out + len);
    icp_buffer_free(out);
    return result;
  }

  template <typename R = void, typename... A>
  R call(const std::string& method, const A&... args) const {
    const bytes reply = call_raw(method, pack_args(args...));
    if constexpr (!std::is_void_v<R>) {
      const detail::RefTarget target{{}, h_, timeout_ms_};
      detail::TargetScope from(&target);
      return unpack<R>(reply);
    }
  }

  // Asynchronous calls. The client must outlive them; destroying it completes them with
  // ICP_ERR_DISCONNECTED.
  std::future<bytes> call_raw_async(const std::string& method, std::span<const std::uint8_t> request) const {
    return detail::start_async<bytes>(detail::copy_bytes(), [&](icp_result_cb cb, void* user_data) {
      return icp_client_call_async(h_, method.c_str(), request.data(), request.size(), timeout_ms_, cb, user_data);
    });
  }

  template <typename R = void, typename... A>
  std::future<R> call_async(const std::string& method, const A&... args) const {
    const bytes request = pack_args(args...);
    return detail::start_async<R>(detail::unpack_as<R>({{}, h_, timeout_ms_}), [&](icp_result_cb cb, void* user_data) {
      return icp_client_call_async(h_, method.c_str(), request.data(), request.size(), timeout_ms_, cb, user_data);
    });
  }

  // One-way call: no reply, no remote error.
  template <typename... A>
  void notify(const std::string& method, const A&... args) const {
    const bytes request = pack_args(args...);
    detail::check(icp_client_notify(h_, method.c_str(), request.data(), request.size()));
  }

  // Events (Phase 4): fn runs on the client's event thread for every event of 'topic',
  // in order, as fn(value) or fn(value, dropped) (events of the topic lost before this
  // one). An exception from fn, or a value that does not unpack as T, is ignored.
  // Destroying the returned Subscription unsubscribes; destroy it before the client.
  //   auto sub = client.subscribe<double>("temp", [](double t) { show(t); });
  template <typename T, typename F>
  Subscription subscribe(const std::string& topic, F fn) const {
    return subscribe_raw(topic, [fn = std::move(fn)](std::span<const std::uint8_t> data, [[maybe_unused]] std::uint64_t dropped) {
      if constexpr (std::is_invocable_v<F&, T, std::uint64_t>) fn(unpack<T>(data), dropped);
      else fn(unpack<T>(data));
    });
  }

  // Bytes of each event, for your own serialization.
  Subscription subscribe_raw(const std::string& topic,
                             std::function<void(std::span<const std::uint8_t>, std::uint64_t dropped)> fn) const;

  icp_client* handle() const { return h_; }

 private:
  icp_client* h_ = nullptr;
  int timeout_ms_ = kDefaultCallTimeoutMs;
};

inline Subscription Client::subscribe_raw(const std::string& topic, Subscription::Fn fn) const {
  return Subscription(h_, topic, std::move(fn));
}

// ---- remote objects (Phase 3, task 6) ---------------------------------------------------------
//
// A handler returns an object that stays in the server; the caller gets an icp::Ref and
// calls methods on that object:
//
//   struct Camera { int grab(int exposure_ms); };
//   const auto camera = icp::Class<Camera>().on("Grab", &Camera::grab);
//   srv.on("OpenCamera", [&](int index) { return icp::Object(std::make_shared<Camera>(index), camera); });
//
//   icp::Ref cam = icp::call<icp::Ref>(peer, "OpenCamera", 0);
//   int image = cam.call<int>("Grab", 20);   // the last copy of 'cam' releases the object
//
// The object is leased to the calling client: it lives while that client is connected
// (and for a grace period after), and is freed when released, revoked or the server stops.

namespace detail {

inline std::string object_method(std::uint64_t id, const std::string& method) {
  char buf[20];
  std::snprintf(buf, sizeof buf, "#%016llx.", static_cast<unsigned long long>(id));
  return buf + method;
}

}  // namespace detail

// A reference to an object in a server. Copies share it; the last copy releases the
// object (one-way, never blocks). A ref read from a reply calls the same peer or client
// handle the reply came through; a ref received as an argument is not bound to a peer
// (bind it with on()) and never releases the object, which belongs to another client.
class Ref {
 public:
  Ref() = default;
  Ref(std::uint64_t id, detail::RefTarget target, bool owner = true)
      : s_(std::make_shared<State>(id, std::move(target), owner)) {}

  std::uint64_t id() const { return s_ ? s_->id : 0; }
  explicit operator bool() const { return s_ != nullptr; }
  bool bound() const { return s_ && (s_->target.client || !s_->target.peer.empty()); }

  // The same object through another peer (e.g. one passed on to this process).
  Ref on(const std::string& peer, int timeout_ms = kDefaultCallTimeoutMs) const {
    return Ref(id(), {peer, nullptr, timeout_ms}, false);
  }

  bytes call_raw(const std::string& method, std::span<const std::uint8_t> request) const {
    const auto& t = target();
    const std::string name = detail::object_method(s_->id, method);
    if (!t.client) return icp::call_raw(t.peer, name, request, t.timeout_ms);
    std::uint8_t* out = nullptr;
    std::size_t len = 0;
    detail::check(icp_client_call(t.client, name.c_str(), request.data(), request.size(), &out, &len, t.timeout_ms));
    bytes result(out, out + len);
    icp_buffer_free(out);
    return result;
  }

  template <typename R = void, typename... A>
  R call(const std::string& method, const A&... args) const {
    const bytes reply = call_raw(method, pack_args(args...));
    if constexpr (!std::is_void_v<R>) {
      detail::TargetScope from(&s_->target);   // objects returned by an object
      return unpack<R>(reply);
    }
  }

  template <typename R = void, typename... A>
  std::future<R> call_async(const std::string& method, const A&... args) const {
    const auto& t = target();
    const bytes request = pack_args(args...);
    const std::string name = detail::object_method(s_->id, method);
    return detail::start_async<R>(detail::unpack_as<R>(t), [&](icp_result_cb cb, void* user_data) {
      return t.client ? icp_client_call_async(t.client, name.c_str(), request.data(), request.size(), t.timeout_ms, cb,
                                              user_data)
                      : icp_call_async(t.peer.c_str(), name.c_str(), request.data(), request.size(), t.timeout_ms, cb,
                                       user_data);
    });
  }

  // Releases the object now instead of with the last copy. Idempotent.
  void release() const {
    if (s_) s_->release();
  }

 private:
  struct State {
    State(std::uint64_t i, detail::RefTarget t, bool o) : id(i), target(std::move(t)), owner(o) {}
    ~State() { release(); }
    State(const State&) = delete;
    State& operator=(const State&) = delete;
    void release() noexcept {
      if (!owner.exchange(false)) return;
      try {
        const std::string name = detail::object_method(id, "~");
        if (target.client) {
          icp_client_notify(target.client, name.c_str(), nullptr, 0);
        } else if (!target.peer.empty()) {   // no one-line one-way call: an asynchronous one
          icp_call_async(target.peer.c_str(), name.c_str(), nullptr, 0, target.timeout_ms,
                         [](int, const std::uint8_t*, std::size_t, void*) {}, nullptr);
        }
      } catch (...) {   // out of memory: the lease frees it later
      }
    }
    std::uint64_t id;
    detail::RefTarget target;
    std::atomic<bool> owner;
  };
  const detail::RefTarget& target() const {
    if (!s_) throw error(ICP_ERR_STATE, "the reference is empty");
    if (!bound()) throw error(ICP_ERR_STATE, "the reference is not bound to a peer: use ref.on(peer)");
    return s_->target;
  }
  std::shared_ptr<State> s_;
};

// The methods of an exported class: icp::Class<Camera>().on("Grab", &Camera::grab). A
// method is a member function or a callable taking T& first; its arguments come as a
// MessagePack array, as for Server::on, and it may return another icp::Object.
template <typename T>
class Class {
 public:
  using Entry = std::function<void(T&, std::span<const std::uint8_t>, icp_reply*)>;

  template <typename F>
  Class& on(const std::string& method, F fn) {
    using Sig = typename detail::fn_traits<F>::signature;
    (*methods_)[method] = make<std::is_member_function_pointer_v<F>>(method, std::move(fn), static_cast<Sig*>(nullptr));
    return *this;
  }

  // Runs one call (the object's C handler).
  void dispatch(T& object, const std::string& method, std::span<const std::uint8_t> request, icp_reply* reply) const {
    const auto it = methods_->find(method);
    if (it == methods_->end()) throw error(ICP_ERR_NOT_FOUND, "the object has no method '" + method + "'");
    it->second(object, request, reply);
  }

 private:
  // Member: R(A...) are the arguments; callable: R(T&, A...), the first is the object.
  template <bool Member, typename F, typename R, typename... A>
  static Entry make(const std::string& method, F fn, R (*)(A...)) {
    if constexpr (Member) return entry<F, A...>(method, std::move(fn));
    else return entry_rest<F, A...>(method, std::move(fn));
  }
  template <typename F, typename Self, typename... P>
  static Entry entry_rest(const std::string& method, F fn) {
    return entry<F, P...>(method, std::move(fn));
  }

  template <typename F, typename... P>
  static Entry entry(std::string method, F fn) {
    return [method = std::move(method), fn = std::move(fn)](T& self, [[maybe_unused]] std::span<const std::uint8_t> request,
                                                           icp_reply* reply) {
      std::tuple<std::decay_t<P>...> args;
      if constexpr (sizeof...(P) > 0) {
        msgpack::object_handle handle;
        try {
          handle = detail::parse(request);
        } catch (const std::exception&) {
          throw error(ICP_ERR_INVALID_ARG, "'" + method + "': request is not MessagePack");
        }
        const msgpack::object& o = handle.get();
        if (o.type != msgpack::type::ARRAY || o.via.array.size != sizeof...(P))
          throw error(ICP_ERR_INVALID_ARG, "'" + method + "' expects " + std::to_string(sizeof...(P)) +
                                               " argument(s) in a MessagePack array");
        read(method, o, args, std::index_sequence_for<P...>{});
      }
      auto run = [&](auto&&... a) -> decltype(auto) { return std::invoke(fn, self, std::forward<decltype(a)>(a)...); };
      using Result = decltype(std::apply(run, std::move(args)));
      if constexpr (std::is_void_v<Result>) {
        std::apply(run, std::move(args));
        detail::set_reply(reply, {});
      } else {
        detail::ExportScope exporting(reply);
        detail::set_reply(reply, pack(std::apply(run, std::move(args))));
      }
    };
  }
  template <typename Tuple, std::size_t... I>
  static void read(const std::string& method, const msgpack::object& o, Tuple& args, std::index_sequence<I...>) {
    (detail::convert(o.via.array.ptr[I], std::get<I>(args), "'" + method + "' argument " + std::to_string(I + 1)), ...);
  }

  std::shared_ptr<std::map<std::string, Entry>> methods_ = std::make_shared<std::map<std::string, Entry>>();
};

// An object to return from a handler: icp::Object(std::make_shared<Camera>(0), camera).
// It is exported when the result is encoded, leased to the calling client; the caller
// reads it as an icp::Ref. The server keeps a reference to the object until it is freed.
class Object {
 public:
  template <typename T>
  Object(std::shared_ptr<T> object, Class<T> cls) {
    if (!object) throw error(ICP_ERR_INVALID_ARG, "icp::Object: the object is null");
    auto held = std::make_shared<Held<T>>(std::move(object), std::move(cls));
    held_ = std::move(held);
  }

  // Exports through the reply being encoded; returns the ID. Used by the MessagePack
  // adaptor; throws icp::error outside a handler's result.
  std::uint64_t export_now() const {
    if (!detail::export_reply)
      throw error(ICP_ERR_STATE, "an icp::Object can only be sent as (part of) a handler's result");
    auto* holder = new std::shared_ptr<Base>(held_);
    std::uint64_t id = 0;
    const int status = icp_object_export(detail::export_reply, holder, &Object::handle, &Object::free, &id);
    if (status != ICP_OK) {
      delete holder;
      detail::throw_status(status, icp_last_error());
    }
    return id;
  }

 private:
  struct Base {
    virtual ~Base() = default;
    virtual void dispatch(const std::string& method, std::span<const std::uint8_t> request, icp_reply* reply) = 0;
  };
  template <typename T>
  struct Held final : Base {
    Held(std::shared_ptr<T> o, Class<T> c) : object(std::move(o)), cls(std::move(c)) {}
    void dispatch(const std::string& method, std::span<const std::uint8_t> request, icp_reply* reply) override {
      cls.dispatch(*object, method, request, reply);
    }
    std::shared_ptr<T> object;
    Class<T> cls;
  };

  static int handle(void* object, const char* method, const std::uint8_t* req, std::size_t len,
                    icp_reply* reply) noexcept {
    try {
      (*static_cast<std::shared_ptr<Base>*>(object))->dispatch(method, {req, len}, reply);
    } catch (const std::exception& ex) {
      icp_reply_error(reply, ex.what());
    } catch (...) {
      icp_reply_error(reply, "unknown C++ exception in an object method");
    }
    return ICP_OK;
  }
  static void free(void* object) noexcept { delete static_cast<std::shared_ptr<Base>*>(object); }

  std::shared_ptr<Base> held_;
};

// ---- typed methods ----------------------------------------------------------------------------

template <typename Sig>
class Method;
template <typename Sig>
class BoundMethod;

// A typed method: name, version and parameter list with directions. The descriptor and
// its signature hash are built from the C++ types; caller and server share the object
// (or the header that defines it).
template <typename R, typename... P>
class Method<R(P...)> {
  template <std::size_t I>
  using param_at = detail::param<std::tuple_element_t<I, std::tuple<P...>>>;
  using values = std::tuple<typename detail::param<P>::value...>;

  static constexpr std::size_t kSent = ((detail::param<P>::dir != ICP_DIR_OUT ? 1 : 0) + ... + 0);
  static constexpr std::size_t kReturned = ((detail::param<P>::dir != ICP_DIR_IN ? 1 : 0) + ... + 0);

  template <typename Q>
  using sent_t = std::conditional_t<detail::param<Q>::dir != ICP_DIR_OUT, std::tuple<typename detail::param<Q>::value>,
                                    std::tuple<>>;
  template <typename Q>
  using returned_t = std::conditional_t<detail::param<Q>::dir != ICP_DIR_IN,
                                        std::tuple<typename detail::param<Q>::value>, std::tuple<>>;
  using sent_values = decltype(std::tuple_cat(std::declval<sent_t<P>>()...));
  using returned_values = decltype(std::tuple_cat(std::declval<returned_t<P>>()...));

 public:
  using function_type = R(P...);   // e.g. int(int, InOut<double>, Out<std::string>)

  // Result of call_async: R when the method has no out or in/out parameters, otherwise
  // a tuple of the result (unless void) and the out and in/out values in order.
  using async_result =
      std::conditional_t<kReturned == 0, R,
                         std::conditional_t<std::is_void_v<R>, returned_values,
                                            decltype(std::tuple_cat(std::declval<std::tuple<
                                                                        std::conditional_t<std::is_void_v<R>, int, R>>>(),
                                                                    std::declval<returned_values>()))>>;

  // param_names: one per parameter, or empty for "p1", "p2", ... (names are documentation:
  // they are not part of the signature hash).
  explicit Method(std::string name, std::uint32_t version = 1, std::vector<std::string> param_names = {},
                  int timeout_ms = kDefaultCallTimeoutMs)
      : d_(std::make_shared<Data>()), timeout_ms_(timeout_ms) {
    if (!param_names.empty() && param_names.size() != sizeof...(P))
      throw error(ICP_ERR_INVALID_ARG, name + ": " + std::to_string(sizeof...(P)) + " parameter names expected");
    for (std::size_t i = 0; i < sizeof...(P); ++i)
      d_->names.push_back(param_names.empty() ? "p" + std::to_string(i + 1) : std::move(param_names[i]));
    d_->name = std::move(name);

    d_->params.resize(sizeof...(P));
    d_->texts.resize(sizeof...(P) + 1);   // sized once: the descriptors point into it
    describe_params(std::index_sequence_for<P...>{});
    d_->desc.struct_size = sizeof(icp_method_desc);
    d_->desc.method = d_->name.c_str();
    d_->desc.version = version;
    d_->desc.params = d_->params.data();
    d_->desc.param_count = d_->params.size();
    d_->desc.result = icp_param_desc{"", ICP_T_VOID, nullptr, nullptr, ICP_DIR_OUT, ICP_PASS_VALUE, 0};
    detail::describe_type<R>(d_->desc.result, d_->texts[sizeof...(P)]);
    detail::check(icp_method_signature(&d_->desc, &d_->signature));
  }

  const std::string& name() const { return d_->name; }
  std::uint32_t version() const { return d_->desc.version; }
  std::uint64_t signature() const { return d_->signature; }
  const icp_method_desc& desc() const { return d_->desc; }
  int timeout_ms() const { return timeout_ms_; }

  // The same method with another call timeout.
  Method with_timeout(int timeout_ms) const {
    Method copy = *this;
    copy.timeout_ms_ = timeout_ms;
    return copy;
  }

  // Call through the connection pool. In/out and out arguments are written after the
  // call returns, and only if it succeeds.
  R call(const std::string& peer, typename detail::param<P>::caller_arg... args) const {
    const bytes request = make_request(args...);
    return read_reply(call_raw(peer, d_->name, request, timeout_ms_), args...);
  }

  // Call through a level 2 client (its own timeout applies).
  R call(const Client& client, typename detail::param<P>::caller_arg... args) const {
    const bytes request = make_request(args...);
    return read_reply(client.call_raw(d_->name, request), args...);
  }

  // Asynchronous call through the connection pool. Pass the in and in/out values only;
  // the future gives async_result: Measure.call_async(peer, 1, 2.0).get() is
  // std::tuple<int, double, std::string> for int(int, InOut<double>, Out<std::string>).
  template <typename... S>
  std::future<async_result> call_async(const std::string& peer, S&&... sent) const {
    const bytes request = make_async_request(std::forward<S>(sent)...);
    return detail::start_async<async_result>(reply_decoder(), [&](icp_result_cb cb, void* user_data) {
      return icp_call_async(peer.c_str(), d_->name.c_str(), request.data(), request.size(), timeout_ms_, cb,
                            user_data);
    });
  }

  // Asynchronous call with a continuation (see icp::call_then):
  // Measure.call_then(peer, [](auto f) { auto [code, gain, unit] = f.get(); }, 1, 2.0).
  template <typename Then, typename... S>
  void call_then(const std::string& peer, Then then, S&&... sent) const {
    const bytes request = make_async_request(std::forward<S>(sent)...);
    detail::start_then<async_result>(reply_decoder(),
                                     std::function<void(std::future<async_result>)>(std::move(then)),
                                     [&](icp_result_cb cb, void* user_data) {
                                       return icp_call_async(peer.c_str(), d_->name.c_str(), request.data(),
                                                             request.size(), timeout_ms_, cb, user_data);
                                     });
  }

  // Asynchronous call through a level 2 client (its own timeout applies; it must
  // outlive the call).
  template <typename... S>
  std::future<async_result> call_async(const Client& client, S&&... sent) const {
    const bytes request = make_async_request(std::forward<S>(sent)...);
    return detail::start_async<async_result>(reply_decoder(), [&](icp_result_cb cb, void* user_data) {
      return icp_client_call_async(client.handle(), d_->name.c_str(), request.data(), request.size(),
                                   client.timeout_ms(), cb, user_data);
    });
  }

  // A callable bound to a peer (through the connection pool, with this method's timeout)
  // or to a client (which must outlive it): auto measure = Measure.bind(peer);
  // int value = measure(1, gain, unit). The building block of typed proxy classes.
  BoundMethod<R(P...)> bind(std::string peer) const;
  BoundMethod<R(P...)> bind(const Client& client) const;

  // Server side of an asynchronous handler: the in and in/out values of a request.
  sent_values read_sent(std::span<const std::uint8_t> request) const {
    const auto handle = detail::parse(request);   // layout already checked by the DLL
    const msgpack::object* a = detail::find_key(handle.get(), "a");
    if (!a || a->type != msgpack::type::ARRAY || a->via.array.size != kSent)
      throw error(ICP_ERR_INVALID_ARG, "'" + d_->name + "': malformed typed request");
    sent_values sent{};
    std::size_t k = 0;
    std::apply([&](auto&... v) {
      ((detail::convert(a->via.array.ptr[k], v, "'" + d_->name + "' argument " + std::to_string(k + 1)), ++k), ...);
    }, sent);
    return sent;
  }

  // Encodes what an asynchronous handler responds (async_result) as { r, o }.
  template <typename V>
  static bytes encode_result(V&& value) {
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> pk(buffer);
    pk.pack_map(2);
    detail::pack_key(pk, "r");
    if constexpr (kReturned == 0) {
      pk.pack(value);
      detail::pack_key(pk, "o");
      pk.pack_array(0);
    } else if constexpr (std::is_void_v<R>) {
      pk.pack_nil();
      detail::pack_key(pk, "o");
      pk.pack_array(static_cast<std::uint32_t>(kReturned));
      std::apply([&pk](const auto&... v) { (pk.pack(v), ...); }, value);
    } else {
      pk.pack(std::get<0>(value));
      detail::pack_key(pk, "o");
      pk.pack_array(static_cast<std::uint32_t>(kReturned));
      pack_tail(pk, value, std::make_index_sequence<kReturned>{});
    }
    return detail::take(buffer);
  }
  static bytes encode_void_result() {   // R void, no in/out or out parameters
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> pk(buffer);
    pk.pack_map(2);
    detail::pack_key(pk, "r");
    pk.pack_nil();
    detail::pack_key(pk, "o");
    pk.pack_array(0);
    return detail::take(buffer);
  }

  // Server side: decodes the request, runs the handler, encodes { r, o }.
  template <typename F>
  bytes serve_request(F& fn, std::span<const std::uint8_t> request) const {
    const auto handle = detail::parse(request);   // layout already checked by the DLL
    const msgpack::object* a = detail::find_key(handle.get(), "a");
    if (!a || a->type != msgpack::type::ARRAY || a->via.array.size != kSent)
      throw error(ICP_ERR_INVALID_ARG, "'" + d_->name + "': malformed typed request");

    values vals{};
    std::size_t k = 0;
    read_in_values(*a, vals, k, std::index_sequence_for<P...>{});

    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> pk(buffer);
    pk.pack_map(2);
    detail::pack_key(pk, "r");
    if constexpr (std::is_void_v<R>) {
      run(fn, vals, std::index_sequence_for<P...>{});
      pk.pack_nil();
    } else {
      pk.pack(run(fn, vals, std::index_sequence_for<P...>{}));
    }
    detail::pack_key(pk, "o");
    pk.pack_array(static_cast<std::uint32_t>(kReturned));
    pack_out_values(pk, vals, std::index_sequence_for<P...>{});
    return detail::take(buffer);
  }

 private:
  struct Data {   // shared, so pointers inside desc stay valid in copies
    std::string name;
    std::vector<std::string> names;
    std::vector<icp_param_desc> params;
    std::vector<std::string> texts;   // type_text of each parameter, then of the result
    icp_method_desc desc{};
    std::uint64_t signature = 0;
  };

  template <std::size_t... I>
  void describe_params(std::index_sequence<I...>) {
    ((d_->params[I] = icp_param_desc{d_->names[I].c_str(), ICP_T_VOID, nullptr, nullptr, param_at<I>::dir,
                                     ICP_PASS_VALUE, 0},
      detail::describe_type<typename param_at<I>::value>(d_->params[I], d_->texts[I])),
     ...);
  }

  bytes make_request(typename detail::param<P>::caller_arg... args) const {
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> pk(buffer);
    pk.pack_map(2);
    detail::pack_key(pk, "sig");
    pk.pack(d_->signature);
    detail::pack_key(pk, "a");
    pk.pack_array(static_cast<std::uint32_t>(kSent));
    (pack_if<detail::param<P>::dir != ICP_DIR_OUT>(pk, args), ...);
    return detail::take(buffer);
  }

  template <typename... S>
  bytes make_async_request(S&&... sent) const {
    static_assert(sizeof...(S) == kSent, "call_async takes the in and in/out values only, in order");
    const sent_values values(std::forward<S>(sent)...);   // converted to the parameter types
    msgpack::sbuffer buffer;
    msgpack::packer<msgpack::sbuffer> pk(buffer);
    pk.pack_map(2);
    detail::pack_key(pk, "sig");
    pk.pack(d_->signature);
    detail::pack_key(pk, "a");
    pk.pack_array(static_cast<std::uint32_t>(kSent));
    std::apply([&pk](const auto&... v) { (pk.pack(v), ...); }, values);
    return detail::take(buffer);
  }

  // Decodes a typed reply into async_result.
  auto reply_decoder() const {
    return [d = d_](std::span<const std::uint8_t> reply) -> async_result {
      msgpack::object_handle handle;
      try {
        handle = detail::parse(reply);
      } catch (const std::exception&) {
        throw error(ICP_ERR_PROTOCOL, "'" + d->name + "': reply is not MessagePack");
      }
      const msgpack::object& map = handle.get();
      const msgpack::object* r = detail::find_key(map, "r");
      const msgpack::object* o = detail::find_key(map, "o");
      if (!r || !o || o->type != msgpack::type::ARRAY || o->via.array.size != kReturned)
        throw error(ICP_ERR_PROTOCOL, "'" + d->name + "': malformed typed reply");
      returned_values outs{};
      std::size_t k = 0;
      std::apply([&](auto&... v) {
        ((detail::convert(o->via.array.ptr[k], v, "'" + d->name + "' value " + std::to_string(k + 1)), ++k), ...);
      }, outs);
      if constexpr (std::is_void_v<R>) {
        if constexpr (kReturned != 0) return outs;
      } else {
        R result{};
        detail::convert(*r, result, "'" + d->name + "' result");
        if constexpr (kReturned == 0) return result;
        else return std::tuple_cat(std::make_tuple(std::move(result)), std::move(outs));
      }
    };
  }

  template <typename Tuple, std::size_t... I>
  static void pack_tail(msgpack::packer<msgpack::sbuffer>& pk, const Tuple& value, std::index_sequence<I...>) {
    (pk.pack(std::get<I + 1>(value)), ...);
  }

  template <bool Send, typename T>
  static void pack_if(msgpack::packer<msgpack::sbuffer>& pk, const T& value) {
    if constexpr (Send) pk.pack(value);
  }

  R read_reply(const bytes& reply, typename detail::param<P>::caller_arg... args) const {
    msgpack::object_handle handle;
    try {
      handle = detail::parse(reply);
    } catch (const std::exception&) {
      throw error(ICP_ERR_PROTOCOL, "'" + d_->name + "': reply is not MessagePack");
    }
    const msgpack::object& map = handle.get();
    const msgpack::object* r = detail::find_key(map, "r");
    const msgpack::object* o = detail::find_key(map, "o");
    if (!r || !o || o->type != msgpack::type::ARRAY || o->via.array.size != kReturned)
      throw error(ICP_ERR_PROTOCOL, "'" + d_->name + "': malformed typed reply");

    // Decode everything first, then write back: a bad reply changes no argument.
    values vals{};
    std::size_t k = 0;
    read_out_values(*o, vals, k, std::index_sequence_for<P...>{});
    auto refs = std::forward_as_tuple(args...);
    if constexpr (std::is_void_v<R>) {
      write_back(refs, vals, std::index_sequence_for<P...>{});
    } else {
      R result{};
      detail::convert(*r, result, "'" + d_->name + "' result");
      write_back(refs, vals, std::index_sequence_for<P...>{});
      return result;
    }
  }

  template <std::size_t... I>
  void read_in_values(const msgpack::object& a, values& vals, std::size_t& k, std::index_sequence<I...>) const {
    ((param_at<I>::dir != ICP_DIR_OUT
          ? detail::convert(a.via.array.ptr[k++], std::get<I>(vals), "'" + d_->name + "' argument '" + d_->names[I] + "'")
          : void()),
     ...);
  }

  template <std::size_t... I>
  void read_out_values(const msgpack::object& o, values& vals, std::size_t& k, std::index_sequence<I...>) const {
    ((param_at<I>::dir != ICP_DIR_IN
          ? detail::convert(o.via.array.ptr[k++], std::get<I>(vals), "'" + d_->name + "' value '" + d_->names[I] + "'")
          : void()),
     ...);
  }

  template <typename Refs, std::size_t... I>
  static void write_back(Refs& refs, values& vals, std::index_sequence<I...>) {
    (assign_if<param_at<I>::dir != ICP_DIR_IN>(std::get<I>(refs), std::get<I>(vals)), ...);
  }

  template <bool Assign, typename Ref, typename V>
  static void assign_if(Ref&& target, V& value) {
    if constexpr (Assign) target = std::move(value);
  }

  template <std::size_t I>
  static decltype(auto) handler_arg(values& vals) {
    if constexpr (param_at<I>::dir == ICP_DIR_IN) return std::move(std::get<I>(vals));
    else return static_cast<typename param_at<I>::value&>(std::get<I>(vals));
  }

  template <typename F, std::size_t... I>
  static decltype(auto) run(F& fn, values& vals, std::index_sequence<I...>) {
    static_assert(std::is_invocable_v<F&, typename detail::param<P>::handler_arg...>,
                  "handler parameters must match the method: T for in, T& for InOut<T> and Out<T>");
    return fn(handler_arg<I>(vals)...);
  }

  template <std::size_t... I>
  static void pack_out_values(msgpack::packer<msgpack::sbuffer>& pk, values& vals, std::index_sequence<I...>) {
    (pack_if<param_at<I>::dir != ICP_DIR_IN>(pk, std::get<I>(vals)), ...);
  }

  std::shared_ptr<Data> d_;
  int timeout_ms_;
};

// ---- bound methods and typed proxies -------------------------------------------------------
//
// C++ has no runtime reflection, so a proxy for a service is a struct of bound methods:
//
//   struct DeviceProxy {
//     explicit DeviceProxy(const std::string& peer)
//         : Measure(device::Measure.bind(peer)), MoveTo(device::MoveTo.bind(peer)) {}
//     icp::Bound<decltype(device::Measure)> Measure;
//     icp::Bound<decltype(device::MoveTo)> MoveTo;
//   };
//   DeviceProxy dev(peer);
//   int value = dev.Measure(1, gain, unit);
//
// The code generator (Phase 2, task 6) writes such structs from a definition file.

template <typename R, typename... P>
class BoundMethod<R(P...)> {
 public:
  BoundMethod(Method<R(P...)> method, std::string peer) : method_(std::move(method)), peer_(std::move(peer)) {}
  BoundMethod(Method<R(P...)> method, const Client& client) : method_(std::move(method)), client_(&client) {}

  // The same as method().call(peer or client, args...).
  R operator()(typename detail::param<P>::caller_arg... args) const {
    return client_ ? method_.call(*client_, args...) : method_.call(peer_, args...);
  }

  // The same as method().call_async(peer or client, in and in/out values...).
  template <typename... S>
  auto async(S&&... sent) const {
    return client_ ? method_.call_async(*client_, std::forward<S>(sent)...)
                   : method_.call_async(peer_, std::forward<S>(sent)...);
  }

  const Method<R(P...)>& method() const { return method_; }
  const std::string& peer() const { return peer_; }   // "" when bound to a client

 private:
  Method<R(P...)> method_;
  std::string peer_;
  const Client* client_ = nullptr;
};

template <typename R, typename... P>
BoundMethod<R(P...)> Method<R(P...)>::bind(std::string peer) const {
  return BoundMethod<R(P...)>(*this, std::move(peer));
}

template <typename R, typename... P>
BoundMethod<R(P...)> Method<R(P...)>::bind(const Client& client) const {
  return BoundMethod<R(P...)>(*this, client);
}

// The bound type of a method object: icp::Bound<decltype(device::Measure)>.
template <typename M>
using Bound = BoundMethod<typename std::remove_cvref_t<M>::function_type>;

namespace detail {

template <typename Sig, typename F>
class TypedHandler final : public Handler {
 public:
  TypedHandler(Method<Sig> method, F fn) : method_(std::move(method)), fn_(std::move(fn)) {}
  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override {
    set_reply(reply, method_.serve_request(fn_, request));
  }

 private:
  Method<Sig> method_;
  F fn_;
};

// Typed method answered later: void(icp::Respond<Method::async_result>, in and in/out values...).
template <typename Sig, typename F>
class AsyncTypedHandler final : public Handler {
  using Result = typename Method<Sig>::async_result;

 public:
  AsyncTypedHandler(Method<Sig> method, F fn) : method_(std::move(method)), fn_(std::move(fn)) {}
  void handle(std::span<const std::uint8_t> request, icp_reply* reply) override {
    auto sent = method_.read_sent(request);
    Reply later = defer(reply);
    run_async(later, [&] { std::apply(fn_, std::tuple_cat(std::make_tuple(respond(later)), std::move(sent))); });
  }

 private:
  static Respond<Result> respond(const Reply& later) {
    if constexpr (std::is_void_v<Result>)
      return Respond<void>(later, [] { return Method<Sig>::encode_void_result(); });
    else
      return Respond<Result>(later, [](Result&& value) { return Method<Sig>::encode_result(std::move(value)); });
  }

  Method<Sig> method_;
  F fn_;
};

}  // namespace detail

// ---- level 2: server ----------------------------------------------------------------------------

class Server {
 public:
  // auth_token "" accepts every client; use a token when listening for other PCs.
  explicit Server(const std::string& endpoint, const std::string& token = {}) : s_(std::make_unique<State>()) {
    detail::check(icp_server_create(endpoint.c_str(), token.c_str(), &s_->h));
  }
  // Stops the server and waits for running handlers. Never destroy a Server from one
  // of its own handlers.
  ~Server() = default;
  Server(Server&&) noexcept = default;
  Server& operator=(Server&&) noexcept = default;

  // Plain function: srv.on("Add", [](int a, int b) { return a + b; }).
  template <typename F>
  Server& on(const std::string& method, F fn) {
    return add(method, std::make_unique<detail::DynamicHandler<F>>(method, std::move(fn)), nullptr);
  }

  // Typed method with in, out and in/out parameters.
  template <typename Sig, typename F>
  Server& on(const Method<Sig>& method, F fn) {
    return add(method.name(), std::make_unique<detail::TypedHandler<Sig, F>>(method, std::move(fn)), &method.desc());
  }

  // Asynchronous handlers: the first parameter is icp::Respond<R>; answer through it
  // later, from any thread. srv.on_async("Add", [](icp::Respond<int> r, int a, int b) { r(a + b); }).
  template <typename F>
  Server& on_async(const std::string& method, F fn) {
    return add(method, std::make_unique<detail::AsyncDynamicHandler<F>>(method, std::move(fn)), nullptr);
  }

  // Typed: void(icp::Respond<Method::async_result>, in and in/out values...).
  template <typename Sig, typename F>
  Server& on_async(const Method<Sig>& method, F fn) {
    return add(method.name(), std::make_unique<detail::AsyncTypedHandler<Sig, F>>(method, std::move(fn)),
               &method.desc());
  }

  Server& on_raw_async(const std::string& method, detail::AsyncRawHandler::Fn fn) {
    return add(method, std::make_unique<detail::AsyncRawHandler>(std::move(fn)), nullptr);
  }

  // Bytes in, bytes out, for your own serialization.
  Server& on_raw(const std::string& method, detail::RawHandler::Fn fn) {
    return add(method, std::make_unique<detail::RawHandler>(std::move(fn)), nullptr);
  }

  // Before start, for a pipe:// server: also admit these accounts as clients
  // ("BUILTIN\\Users;CONTOSO\\svc-icp"), or a complete DACL ("D:..."); see
  // icp_server_set_pipe_access. "" : only the server's user and SYSTEM (the default).
  void set_pipe_access(const std::string& accounts) {
    detail::check(icp_server_set_pipe_access(s_->h, accounts.c_str()));
  }

  // Before start, for a tls:// server: its certificate, and which clients it admits
  // (tls.peers; empty: any certificate of the CA). Reads the files now (icp_server_set_tls).
  void set_tls(const Tls& tls) {
    const icp_tls_config c = tls.c_config();
    detail::check(icp_server_set_tls(s_->h, &c));
  }

  // Who may call the methods matching 'method' ("Move", "Motion.*", "*"): verified caller
  // names, comma-separated ("pc-a, pc-b"), "*" for any verified caller, "" for nobody;
  // nullopt removes the rule (icp_server_allow; Phase 5). Any time.
  void allow(const std::string& method, const std::optional<std::string>& names) {
    detail::check(icp_server_allow(s_->h, method.c_str(), names ? names->c_str() : nullptr));
  }

  void start(int worker_threads = 0) { detail::check(icp_server_start(s_->h, worker_threads)); }
  void stop() { detail::check(icp_server_stop(s_->h)); }

  // Actual endpoint after start (with the port chosen for ":0"), "" before.
  std::string endpoint() const {
    const char* ep = icp_server_endpoint(s_->h);
    return ep ? ep : "";
  }

  // Events (Phase 4): sends 'value' to every client subscribed to 'topic'; never waits.
  //   srv.publish("temp", 21.5);
  template <typename T>
  void publish(const std::string& topic, const T& value) const {
    publish_raw(topic, pack(value));
  }
  void publish_raw(const std::string& topic, std::span<const std::uint8_t> data) const {
    detail::check(icp_server_publish(s_->h, topic.c_str(), data.data(), data.size()));
  }

  icp_server* handle() const { return s_->h; }

 private:
  struct State {
    icp_server* h = nullptr;
    std::vector<std::unique_ptr<detail::Handler>> handlers;
    // The server goes first: it waits for running handlers before they are freed.
    ~State() { icp_server_destroy(h); }
  };

  Server& add(const std::string& method, std::unique_ptr<detail::Handler> handler, const icp_method_desc* desc) {
    detail::Handler* raw = handler.get();
    s_->handlers.push_back(std::move(handler));
    const int status = desc ? icp_server_register_typed(s_->h, desc, detail::invoke_handler, raw)
                            : icp_server_register(s_->h, method.c_str(), detail::invoke_handler, raw);
    if (status != ICP_OK) {
      const std::string message = icp_last_error();
      s_->handlers.pop_back();
      detail::throw_status(status, message);
    }
    return *this;
  }

  std::unique_ptr<State> s_;
};

// ---- level 3: default server --------------------------------------------------------------------
// Handlers given to icp::serve live as long as the process: the default server is
// never destroyed (see icp_shutdown).

namespace detail {

inline void serve_handler(const std::string& method, std::unique_ptr<Handler> handler, const icp_method_desc* desc) {
  const int status = desc ? icp_serve_typed(desc, invoke_handler, handler.get())
                          : icp_serve(method.c_str(), invoke_handler, handler.get());
  if (status != ICP_OK) throw_status(status, icp_last_error());
  handler.release();   // owned by the default server from now on
}

}  // namespace detail

template <typename F>
void serve(const std::string& method, F fn) {
  detail::serve_handler(method, std::make_unique<detail::DynamicHandler<F>>(method, std::move(fn)), nullptr);
}

template <typename Sig, typename F>
void serve(const Method<Sig>& method, F fn) {
  detail::serve_handler(method.name(), std::make_unique<detail::TypedHandler<Sig, F>>(method, std::move(fn)),
                        &method.desc());
}

inline void serve_raw(const std::string& method, detail::RawHandler::Fn fn) {
  detail::serve_handler(method, std::make_unique<detail::RawHandler>(std::move(fn)), nullptr);
}

// Asynchronous handlers on the default server (see Server::on_async).
template <typename F>
void serve_async(const std::string& method, F fn) {
  detail::serve_handler(method, std::make_unique<detail::AsyncDynamicHandler<F>>(method, std::move(fn)), nullptr);
}

template <typename Sig, typename F>
void serve_async(const Method<Sig>& method, F fn) {
  detail::serve_handler(method.name(), std::make_unique<detail::AsyncTypedHandler<Sig, F>>(method, std::move(fn)),
                        &method.desc());
}

inline void serve_raw_async(const std::string& method, detail::AsyncRawHandler::Fn fn) {
  detail::serve_handler(method, std::make_unique<detail::AsyncRawHandler>(std::move(fn)), nullptr);
}

inline void listen(const std::string& endpoint, int worker_threads = 0) {
  detail::check(icp_listen(endpoint.c_str(), worker_threads));
}

// Actual endpoint of the default server, "" before listen.
inline std::string listen_endpoint() {
  const char* ep = icp_listen_endpoint();
  return ep ? ep : "";
}

// Heartbeats of connections opened after this call (icp_set_heartbeat): an idle
// connection sends one every interval_ms, and a connection that has received nothing for
// timeout_ms is closed, so its waiting calls fail at once with ICP_ERR_DISCONNECTED.
// Defaults 1000 and 3000; set_heartbeat(0, 0) turns heartbeats off. Throws icp::error
// for other values unless 0 < interval_ms < timeout_ms.
inline void set_heartbeat(int interval_ms, int timeout_ms) { detail::check(icp_set_heartbeat(interval_ms, timeout_ms)); }

// The process's certificate for the one-line calls to tls:// peers and a later listen() on a
// tls:// endpoint (icp_set_tls; Phase 5). clear_tls() removes it.
inline void set_tls(const Tls& tls) {
  const icp_tls_config c = tls.c_config();
  detail::check(icp_set_tls(&c));
}
inline void clear_tls() { detail::check(icp_set_tls(nullptr)); }

// Server::allow for the default server (icp_allow), before or after listen().
inline void allow(const std::string& method, const std::optional<std::string>& names) {
  detail::check(icp_allow(method.c_str(), names ? names->c_str() : nullptr));
}

// Refuses plain tcp:// to or on network addresses in this process (icp_set_require_tls).
inline void set_require_tls(bool on) { detail::check(icp_set_require_tls(on ? 1 : 0)); }

// Routes the library's log (refused connections, servers without encryption on the
// network, ...) to 'logger', which runs on library threads; nullptr switches it off
// (icp_set_logger). The function must stay valid until it is replaced.
using Logger = void (*)(int level, const char* message);
namespace detail {
inline std::atomic<Logger> g_logger{nullptr};
}
inline void set_logger(Logger logger, int min_level = ICP_LOG_INFO) {
  detail::g_logger = logger;
  if (!logger) return icp_set_logger(nullptr, min_level, nullptr);
  icp_set_logger([](int level, const char* message, void*) {
                   if (Logger l = detail::g_logger.load()) l(level, message);
                 },
                 min_level, nullptr);
}

// ---- call chaining (Phase 3) ---------------------------------------------------
//
// A handler's calls continue the chain of its request on their own: same trace ID, the
// deadline that is left, one hop deeper (see icpservice.h). So do calls from call_then
// callbacks. Code that continues on a thread of its own takes the chain along:
//
//   auto chain = icp::CallChain::current();
//   std::thread([chain] { icp::ChainScope in(chain); icp::call<int>(...); }).detach();
//
// Cancelling (task 5): calls made in a chain from CallChain::start() end with
// ICP_ERR_CANCELLED when it is cancelled, and their servers are told:
//
//   auto chain = icp::CallChain::start();
//   std::future<int> f;
//   { icp::ChainScope in(chain); f = icp::call_async<int>(peer, "Inspect", path); }
//   chain.cancel();   // f.get() throws icp::error with ICP_ERR_CANCELLED
//
// A handler stops when CallChain::current().cancelled() is true, or registers
// on_cancel; its chain is cancelled when its caller cancels, its deadline passes, its
// caller's connection closes or its server stops.

// The call chain a thread is in; empty when the thread is not handling a call.
class CallChain {
 public:
  CallChain() = default;
  static CallChain current() {
    CallChain c;
    if (icp_context* h = icp_context_get()) c.h_.reset(h, icp_context_free);
    return c;
  }

  // A new chain to cancel calls with (icp_context_create): inside a handler it continues
  // the handler's chain and is cancelled with it. 'timeout' sets a deadline for its calls.
  static CallChain start(std::optional<std::chrono::milliseconds> timeout = std::nullopt) {
    icp_context* h = icp_context_create(timeout ? static_cast<int>(timeout->count()) : -1);
    if (!h) throw error(ICP_ERR_INTERNAL, "icp_context_create: out of memory");
    CallChain c;
    c.h_.reset(h, icp_context_free);
    return c;
  }

  // Cancels the chain: its waiting calls end with ICP_ERR_CANCELLED and their servers are
  // told. Throws icp::error (ICP_ERR_STATE) when empty.
  void cancel() const {
    if (!h_) throw error(ICP_ERR_STATE, "cancel: the call chain is empty");
    detail::check(icp_context_cancel(h_.get()));
  }
  // Cancelled, or its deadline has passed; false when empty.
  bool cancelled() const { return h_ && icp_context_cancelled(h_.get()) == 1; }
  // 'fn(true)' once when the chain is cancelled (at once if it is), or 'fn(false)' once when
  // it ends first; on a DLL callback thread. Throws icp::error (ICP_ERR_STATE) when empty.
  void on_cancel(std::function<void(bool cancelled)> fn) const {
    if (!h_) throw error(ICP_ERR_STATE, "on_cancel: the call chain is empty");
    auto* heap = new std::function<void(bool)>(std::move(fn));
    const int status = icp_context_on_cancel(
        h_.get(),
        [](int cancelled, void* user_data) {
          std::unique_ptr<std::function<void(bool)>> f(static_cast<std::function<void(bool)>*>(user_data));
          try {
            (*f)(cancelled != 0);
          } catch (...) {   // must not cross into the DLL
          }
        },
        heap);
    if (status != ICP_OK) {
      delete heap;
      detail::throw_status(status, icp_last_error());
    }
  }

  bool empty() const noexcept { return !h_; }
  explicit operator bool() const noexcept { return !empty(); }

  // Trace ID made by the first call of the chain; "" when empty.
  std::string trace() const { return info().trace; }
  // Depth: 0 in the handler of a call from outside any handler.
  int hop() const { return info().hop; }
  // Time left before the deadline; nullopt without a deadline (or when empty).
  std::optional<std::chrono::milliseconds> remaining() const {
    const int ms = info().remaining_ms;
    if (ms < 0) return std::nullopt;
    return std::chrono::milliseconds(ms);
  }
  // The verified name of the caller of the request this chain belongs to: certificate name
  // over tls://, Windows account over pipe://, "" over tcp:// (or when empty).
  std::string caller() const { return names().first; }
  // The first caller of the chain, as the callers in between report it: for logs only.
  std::string origin() const { return names().second; }

 private:
  friend class ChainScope;
  struct Info {
    std::string trace;
    int remaining_ms = -1;
    int hop = 0;
  };
  Info info() const {
    Info i;
    if (!h_) return i;
    char trace[128];
    detail::check(icp_context_info(h_.get(), trace, sizeof trace, &i.remaining_ms, &i.hop));
    i.trace = trace;
    return i;
  }
  std::pair<std::string, std::string> names() const {
    if (!h_) return {};
    char caller[512];
    char origin[512];
    detail::check(icp_context_caller(h_.get(), caller, sizeof caller, origin, sizeof origin));
    return {caller, origin};
  }
  std::shared_ptr<icp_context> h_;
};

// Puts this thread in 'chain' for its lifetime, then back in the chain it was in.
class ChainScope {
 public:
  explicit ChainScope(const CallChain& chain) : previous_(CallChain::current()) {
    icp_context_set(chain.h_.get());
  }
  ~ChainScope() { icp_context_set(previous_.h_.get()); }
  ChainScope(const ChainScope&) = delete;
  ChainScope& operator=(const ChainScope&) = delete;

 private:
  CallChain previous_;
};

inline void shutdown() { icp_shutdown(); }

}  // namespace icp

// MessagePack: an object reference is extension type 1 holding the ID (8 bytes, big-endian).
namespace msgpack {
MSGPACK_API_VERSION_NAMESPACE(MSGPACK_DEFAULT_API_NS) {
namespace adaptor {

template <>
struct convert<icp::Ref> {
  const msgpack::object& operator()(const msgpack::object& o, icp::Ref& v) const {
    if (o.type != msgpack::type::EXT || o.via.ext.type() != 1 || o.via.ext.size != 8) throw msgpack::type_error();
    std::uint64_t id = 0;
    for (int i = 0; i < 8; ++i) id = id << 8 | static_cast<std::uint8_t>(o.via.ext.data()[i]);
    const icp::detail::RefTarget* t = icp::detail::ref_target;
    v = t ? icp::Ref(id, *t, true) : icp::Ref(id, {}, false);
    return o;
  }
};

namespace detail_icp {
template <typename Stream>
void pack_ref_id(msgpack::packer<Stream>& o, std::uint64_t id) {
  char buf[8];
  for (int i = 0; i < 8; ++i) buf[i] = static_cast<char>(id >> (56 - 8 * i));
  o.pack_ext(8, 1);
  o.pack_ext_body(buf, 8);
}
}  // namespace detail_icp

template <>
struct pack<icp::Ref> {
  template <typename Stream>
  msgpack::packer<Stream>& operator()(msgpack::packer<Stream>& o, const icp::Ref& v) const {
    detail_icp::pack_ref_id(o, v.id());
    return o;
  }
};

template <>
struct pack<icp::Object> {
  template <typename Stream>
  msgpack::packer<Stream>& operator()(msgpack::packer<Stream>& o, const icp::Object& v) const {
    detail_icp::pack_ref_id(o, v.export_now());
    return o;
  }
};

}  // namespace adaptor
}  // MSGPACK_API_VERSION_NAMESPACE(MSGPACK_DEFAULT_API_NS)
}  // namespace msgpack
