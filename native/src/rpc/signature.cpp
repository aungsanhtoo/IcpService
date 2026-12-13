// signature.cpp - see signature.hpp.

#include "rpc/signature.hpp"

#include "protocol/frame.hpp"

#include <cstring>
#include <stdexcept>

namespace icp::rpc {

namespace {

constexpr std::size_t kMaxParams = 64;
constexpr std::size_t kMaxTypeName = 256;

[[noreturn]] void invalid(const std::string& what) { throw std::invalid_argument(what); }

std::string checked_name(const char* name, std::size_t max_len, const std::string& what) {
  if (!name || !*name) invalid(what + " is missing");
  std::string s(name);
  if (s.size() > max_len) invalid(what + " is longer than " + std::to_string(max_len) + " bytes");
  return s;
}

// The enum fields of a description come from C, C# or Python and may hold any int. Reading
// an out-of-range value as the C++ enum type is undefined behaviour, so validation reads the
// stored int instead (the C enums are int-sized).
template <typename Enum>
int raw(const Enum& field) {
  static_assert(sizeof(Enum) == sizeof(int), "C enums in icpservice.h are int-sized");
  int value;
  std::memcpy(&value, &field, sizeof value);
  return value;
}

const char* type_word(int t) {
  switch (t) {
    case ICP_T_VOID: return "void";
    case ICP_T_BOOL: return "bool";
    case ICP_T_I32: return "i32";
    case ICP_T_I64: return "i64";
    case ICP_T_U64: return "u64";
    case ICP_T_F64: return "f64";
    case ICP_T_STRING: return "string";
    case ICP_T_BYTES: return "bytes";
    case ICP_T_ARRAY: return "array";
    case ICP_T_MAP: return "map";
    case ICP_T_STRUCT: return "struct";
    case ICP_T_OBJECT: return "object";
  }
  return nullptr;
}

const char* dir_word(int d) {
  switch (d) {
    case ICP_DIR_IN: return "in";
    case ICP_DIR_OUT: return "out";
    case ICP_DIR_INOUT: return "inout";
  }
  return nullptr;
}

const char* pass_suffix(int p) {
  switch (p) {
    case ICP_PASS_VALUE: return "";
    case ICP_PASS_REMOTE_REF: return " ref";
    case ICP_PASS_SHARED_BUFFER: return " shm";
    case ICP_PASS_CALLBACK: return " cb";
  }
  return nullptr;
}

// "<type>[ <pass>]" for a parameter or the result. 'what' names it in errors.
std::string type_text(const icp_param_desc& p, bool is_result, const std::string& what) {
  const int type = raw(p.type);
  const char* word = type_word(type);
  if (!word) invalid(what + ": unknown type " + std::to_string(type));
  if (type == ICP_T_VOID && !is_result) invalid(what + ": a parameter cannot be void");

  std::string text = word;
  if (type == ICP_T_ARRAY) {
    const int elem_type = raw(p.elem_type);
    const char* elem = type_word(elem_type);
    if (!elem || elem_type == ICP_T_VOID)
      invalid(what + ": invalid array element type " + std::to_string(elem_type));
    text += "<";
    text += elem;
    text += ">";
  } else if (type == ICP_T_STRUCT || type == ICP_T_OBJECT) {
    text += ":" + checked_name(p.type_name, kMaxTypeName, what + ": type_name");
  }

  const char* pass = pass_suffix(raw(p.pass));
  if (!pass) invalid(what + ": unknown passing mode " + std::to_string(raw(p.pass)));
  return text + pass;
}

}  // namespace

std::uint64_t fnv1a64(std::string_view text) noexcept {
  std::uint64_t h = 0xcbf29ce484222325ull;
  for (const char c : text) {
    h ^= static_cast<unsigned char>(c);
    h *= 0x100000001b3ull;
  }
  return h;
}

std::string canonical_signature(const icp_method_desc& desc) {
  if (desc.struct_size < sizeof(icp_method_desc))
    invalid("icp_method_desc.struct_size is " + std::to_string(desc.struct_size) + ", expected " +
            std::to_string(sizeof(icp_method_desc)));
  const std::string method = checked_name(desc.method, protocol::kMaxMethodLength, "method name");
  if (desc.version < 1) invalid(method + ": version must be 1 or higher");
  if (desc.param_count > kMaxParams)
    invalid(method + ": more than " + std::to_string(kMaxParams) + " parameters");
  if (desc.param_count > 0 && !desc.params) invalid(method + ": params is NULL");

  std::string text = method + "@" + std::to_string(desc.version) + "(";
  bool first = true;
  bool seen_optional = false;
  for (std::size_t i = 0; i < desc.param_count; ++i) {
    const icp_param_desc& p = desc.params[i];
    const std::string what = method + " parameter " + std::to_string(i + 1);
    checked_name(p.name, kMaxTypeName, what + ": name");
    const char* dir = dir_word(raw(p.dir));
    if (!dir) invalid(what + ": unknown direction " + std::to_string(raw(p.dir)));
    const std::string type = type_text(p, false, what);

    if (p.optional) {
      if (p.dir != ICP_DIR_IN) invalid(what + ": only 'in' parameters can be optional");
      seen_optional = true;
      continue;   // optional parameters are not part of the hash
    }
    if (seen_optional) invalid(what + ": optional parameters must come last");

    if (!first) text += ",";
    first = false;
    text += dir;
    text += " ";
    text += type;
  }
  text += ")->" + type_text(desc.result, true, method + " result");
  return text;
}

TypedMethod describe(const icp_method_desc& desc, bool for_registration) {
  TypedMethod m;
  m.signature = fnv1a64(canonical_signature(desc));   // validates first
  m.method = desc.method;
  m.version = desc.version;

  for (std::size_t i = 0; i < desc.param_count; ++i) {
    const icp_param_desc& p = desc.params[i];
    if (for_registration && p.pass != ICP_PASS_VALUE)
      invalid(m.method + " parameter " + std::to_string(i + 1) +
              ": only passing by value is supported in this version");
    if (p.dir == ICP_DIR_OUT) continue;
    ++m.max_args;
    if (!p.optional) ++m.min_args;
  }
  if (for_registration && desc.result.pass != ICP_PASS_VALUE)
    invalid(m.method + " result: only passing by value is supported in this version");
  return m;
}

}  // namespace icp::rpc
