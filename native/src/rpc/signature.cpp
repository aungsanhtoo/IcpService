// signature.cpp - see signature.hpp.

#include "rpc/signature.hpp"

#include "protocol/frame.hpp"

#include <cstring>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace icp::rpc {

namespace {

constexpr std::size_t kMaxParams = 64;
constexpr std::size_t kMaxTypeName = 256;
constexpr std::size_t kMaxTypeText = 1024;
constexpr int kMaxTypeDepth = 16;

[[noreturn]] void invalid(const std::string& what) { throw std::invalid_argument(what); }

std::string checked_name(const char* name, std::size_t max_len, const std::string& what) {
  if (!name || !*name) invalid(what + " is missing");
  std::string s(name);
  if (s.size() > max_len) invalid(what + " is longer than " + std::to_string(max_len) + " bytes");
  return s;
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

// Parses a wire type text ("array<map<string,i64>>", "struct:Point"; spaces ignored)
// into its canonical form without spaces, and reports the top-level type.
class TypeParser {
 public:
  TypeParser(std::string_view text, std::string what) : text_(text), what_(std::move(what)) {}

  std::string parse(int& top, std::string& name) {
    if (text_.size() > kMaxTypeText) fail("longer than " + std::to_string(kMaxTypeText) + " bytes");
    std::string out = type(0, &top, &name);
    skip();
    if (pos_ != text_.size()) fail("unexpected '" + std::string(1, text_[pos_]) + "'");
    return out;
  }

 private:
  [[noreturn]] void fail(const std::string& why) const {
    invalid(what_ + ": type_text \"" + std::string(text_) + "\": " + why);
  }

  void skip() {
    while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t')) ++pos_;
  }

  void expect(char c) {
    skip();
    if (pos_ >= text_.size() || text_[pos_] != c) fail(std::string("expected '") + c + "'");
    ++pos_;
  }

  // A word or a name: anything up to a space or one of < > , :
  std::string word() {
    skip();
    const std::size_t start = pos_;
    while (pos_ < text_.size() && !std::strchr(" \t<>,:", text_[pos_])) ++pos_;
    if (pos_ == start) fail(pos_ < text_.size() ? "expected a type" : "ends early");
    return std::string(text_.substr(start, pos_ - start));
  }

  std::string type(int depth, int* top = nullptr, std::string* name = nullptr) {
    if (depth > kMaxTypeDepth) fail("nested deeper than " + std::to_string(kMaxTypeDepth) + " levels");
    const std::string w = word();
    if (w == "array") {
      expect('<');
      std::string elem = type(depth + 1);
      expect('>');
      if (top) *top = ICP_T_ARRAY;
      return "array<" + elem + ">";
    }
    if (w == "map") {
      expect('<');
      const std::string key = word();
      if (key != "string" && key != "i32" && key != "i64" && key != "u64" && key != "bool")
        fail("map keys must be bool, i32, i64, u64 or string, not '" + key + "'");
      expect(',');
      std::string value = type(depth + 1);
      expect('>');
      if (top) *top = ICP_T_MAP;
      return "map<" + key + "," + value + ">";
    }
    if (w == "struct" || w == "object") {
      expect(':');
      std::string n = word();
      if (n.size() > kMaxTypeName) fail("name longer than " + std::to_string(kMaxTypeName) + " bytes");
      if (top) *top = w == "struct" ? ICP_T_STRUCT : ICP_T_OBJECT;
      if (name) *name = n;
      return w + ":" + n;
    }
    for (int t : {ICP_T_BOOL, ICP_T_I32, ICP_T_I64, ICP_T_U64, ICP_T_F64, ICP_T_STRING, ICP_T_BYTES}) {
      if (w == type_word(t)) {
        if (top) *top = t;
        return w;
      }
    }
    fail("unknown type '" + w + "'");
  }

  std::string_view text_;
  std::string what_;
  std::size_t pos_ = 0;
};

// "<type>[ <pass>]" for a parameter or the result. 'what' names it in errors.
std::string type_text(const icp_param_desc& p, bool is_result, const std::string& what) {
  const int type = p.type;
  const char* word = type_word(type);
  if (!word) invalid(what + ": unknown type " + std::to_string(type));
  if (type == ICP_T_VOID && !is_result) invalid(what + ": a parameter cannot be void");

  std::string text;
  if (p.type_text) {
    int top = ICP_T_VOID;
    std::string name;
    text = TypeParser(p.type_text, what).parse(top, name);
    if (top != type)
      invalid(what + ": type_text \"" + std::string(p.type_text) + "\" does not match type " + word);
    if ((type == ICP_T_STRUCT || type == ICP_T_OBJECT) && p.type_name && name != p.type_name)
      invalid(what + ": type_text \"" + std::string(p.type_text) + "\" does not match type_name \"" +
              p.type_name + "\"");
  } else if (type == ICP_T_ARRAY || type == ICP_T_MAP) {
    invalid(what + ": type_text is required for " + word + " types, e.g. \"" +
            (type == ICP_T_ARRAY ? "array<f64>" : "map<string,i64>") + "\"");
  } else if (type == ICP_T_STRUCT || type == ICP_T_OBJECT) {
    text = std::string(word) + ":" + checked_name(p.type_name, kMaxTypeName, what + ": type_name");
  } else {
    text = word;
  }

  const char* pass = pass_suffix(p.pass);
  if (!pass) invalid(what + ": unknown passing mode " + std::to_string(p.pass));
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
    const char* dir = dir_word(p.dir);
    if (!dir) invalid(what + ": unknown direction " + std::to_string(p.dir));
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
