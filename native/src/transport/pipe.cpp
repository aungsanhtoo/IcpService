// pipe.cpp - see pipe.hpp.

#ifdef _WIN32

#include "transport/pipe.hpp"

#include "transport/errors.hpp"

#include <asio/bind_executor.hpp>
#include <asio/strand.hpp>
#include <asio/windows/overlapped_ptr.hpp>

#include <sddl.h>
#include <windows.h>

#include <algorithm>
#include <exception>
#include <cstdio>
#include <vector>

namespace icp::transport {

namespace {

constexpr DWORD kBufferSize = 64 * 1024;

std::error_code last_error() { return {static_cast<int>(GetLastError()), asio::error::get_system_category()}; }

struct HandleCloser {
  void operator()(HANDLE h) const {
    if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h);
  }
};
using UniqueHandle = std::unique_ptr<void, HandleCloser>;

// String SID of the user running this process, e.g. "S-1-5-21-...".
std::wstring current_user_sid() {
  HANDLE raw = nullptr;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &raw))
    throw TransportError(ICP_ERR_INTERNAL, "cannot read the process token: " + last_error().message());
  UniqueHandle token(raw);
  DWORD size = 0;
  GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
  std::vector<std::uint8_t> buffer(size);
  if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size))
    throw TransportError(ICP_ERR_INTERNAL, "cannot read the process user: " + last_error().message());
  LPWSTR text = nullptr;
  if (!ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid, &text))
    throw TransportError(ICP_ERR_INTERNAL, "cannot convert the user SID: " + last_error().message());
  std::wstring sid(text);
  LocalFree(text);
  return sid;
}

std::wstring widen(const std::string& text) {
  if (text.empty()) return {};
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
                                    nullptr, 0);
  if (n <= 0) throw TransportError(ICP_ERR_INVALID_ARG, "not valid UTF-8: '" + text + "'");
  std::wstring wide(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), n);
  return wide;
}

std::string narrow(const std::wstring& text) {
  if (text.empty()) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr,
                                    nullptr);
  std::string out(static_cast<std::size_t>(n), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::string trim(const std::string& text) {
  const auto first = text.find_first_not_of(" \t");
  if (first == std::string::npos) return {};
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

// String SID of an account name ("BUILTIN\\Users", "CONTOSO\\svc", "Everyone"), or of a
// string SID given as is ("S-1-5-32-545").
std::wstring account_sid(const std::string& account) {
  const std::wstring name = widen(account);
  PSID sid = nullptr;
  if (name.rfind(L"S-1-", 0) == 0 && ConvertStringSidToSidW(name.c_str(), &sid)) {
    LocalFree(sid);
    return name;
  }
  DWORD sid_size = 0, domain_size = 0;
  SID_NAME_USE use{};
  LookupAccountNameW(nullptr, name.c_str(), nullptr, &sid_size, nullptr, &domain_size, &use);
  if (sid_size == 0)
    throw TransportError(ICP_ERR_INVALID_ARG, "unknown account '" + account + "': " + last_error().message());
  std::vector<std::uint8_t> buffer(sid_size);
  std::wstring domain(domain_size, L'\0');
  if (!LookupAccountNameW(nullptr, name.c_str(), buffer.data(), &sid_size, domain.data(), &domain_size, &use))
    throw TransportError(ICP_ERR_INVALID_ARG, "unknown account '" + account + "': " + last_error().message());
  LPWSTR text = nullptr;
  if (!ConvertSidToStringSidW(buffer.data(), &text))
    throw TransportError(ICP_ERR_INTERNAL, "cannot convert the SID of '" + account + "': " + last_error().message());
  std::wstring result(text);
  LocalFree(text);
  return result;
}

std::string pid_text(HANDLE pipe) {
  ULONG pid = 0;
  return GetNamedPipeClientProcessId(pipe, &pid) ? " (pid " + std::to_string(pid) + ")" : std::string();
}

}  // namespace

std::string pipe_client_account(void* pipe) {
  if (!ImpersonateNamedPipeClient(pipe)) return {};
  HANDLE raw = nullptr;
  const BOOL opened = OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &raw);
  // A thread left impersonating would run everything after it as the client.
  if (!RevertToSelf()) std::terminate();
  if (!opened) return {};
  UniqueHandle token(raw);
  DWORD size = 0;
  GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
  std::vector<std::uint8_t> buffer(size);
  if (!size || !GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size)) return {};
  PSID sid = reinterpret_cast<TOKEN_USER*>(buffer.data())->User.Sid;
  wchar_t name[256];
  wchar_t domain[256];
  DWORD name_size = 256;
  DWORD domain_size = 256;
  SID_NAME_USE use;
  if (LookupAccountSidW(nullptr, sid, name, &name_size, domain, &domain_size, &use))
    return domain_size ? narrow(domain) + "\\" + narrow(name) : narrow(name);
  LPWSTR text = nullptr;   // an account this PC cannot name (a deleted user): its SID
  if (!ConvertSidToStringSidW(sid, &text)) return {};
  std::string result = narrow(text);
  LocalFree(text);
  return result;
}

std::wstring pipe_path(const std::string& name) {
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()),
                                    nullptr, 0);
  if (n <= 0) throw TransportError(ICP_ERR_INVALID_ARG, "pipe name is not valid UTF-8");
  std::wstring wide(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), n);
  return L"\\\\.\\pipe\\" + wide;
}

std::string resolve_pipe_access(const std::string& accounts) {
  const std::string text = trim(accounts);
  if (text.empty()) return {};
  if (text.rfind("D:", 0) == 0) {   // a complete DACL: check it now
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(widen(text).c_str(), SDDL_REVISION_1, &descriptor,
                                                              nullptr))
      throw TransportError(ICP_ERR_INVALID_ARG, "invalid SDDL '" + text + "': " + last_error().message());
    LocalFree(descriptor);
    return text;
  }
  char rights[16];
  std::snprintf(rights, sizeof rights, "0x%lx", kPipeClientAccess);
  std::string aces;
  std::size_t start = 0;
  while (start <= text.size()) {
    const auto end = std::min(text.find(';', start), text.size());
    const std::string account = trim(text.substr(start, end - start));
    if (!account.empty()) aces += "(A;;" + std::string(rights) + ";;;" + narrow(account_sid(account)) + ")";
    start = end + 1;
  }
  return aces;
}

// ---- listener ---------------------------------------------------------------------------

// DACL: full access for the current user and SYSTEM only; protected from inheritance. Plus
// the client-only ACEs of resolve_pipe_access, or a complete DACL from it.
struct PipeListener::SecurityDescriptor {
  explicit SecurityDescriptor(const std::string& access) {
    const std::wstring sddl = access.rfind("D:", 0) == 0
                                  ? widen(access)
                                  : L"D:P(A;;GA;;;" + current_user_sid() + L")(A;;GA;;;SY)" + widen(access);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
      throw TransportError(ICP_ERR_INTERNAL, "cannot build the pipe security descriptor: " + last_error().message());
    attributes.nLength = sizeof attributes;
    attributes.lpSecurityDescriptor = descriptor;
    attributes.bInheritHandle = FALSE;
  }
  ~SecurityDescriptor() { LocalFree(descriptor); }

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  SECURITY_ATTRIBUTES attributes{};
};

std::shared_ptr<PipeListener> PipeListener::create(asio::io_context& io, asio::any_io_executor executor,
                                                   std::string name, std::string access) {
  return std::shared_ptr<PipeListener>(new PipeListener(io, std::move(executor), std::move(name), std::move(access)));
}

PipeListener::PipeListener(asio::io_context& io, asio::any_io_executor executor, std::string name,
                           std::string access)
    : io_(io),
      executor_(std::move(executor)),
      name_(std::move(name)),
      path_(pipe_path(name_)),
      access_(std::move(access)) {}

PipeListener::~PipeListener() = default;

std::optional<PipeStream> PipeListener::create_instance(bool first, std::error_code& ec) {
  const DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0);
  const DWORD pipe_mode = PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS;
  HANDLE h = CreateNamedPipeW(path_.c_str(), open_mode, pipe_mode, PIPE_UNLIMITED_INSTANCES, kBufferSize,
                              kBufferSize, 0, &security_->attributes);
  if (h == INVALID_HANDLE_VALUE) {
    ec = last_error();
    return std::nullopt;
  }
  ec.clear();
  // Each instance gets its own strand: it becomes the session's stream once connected.
  return PipeStream(asio::make_strand(io_), h);
}

void PipeListener::open() {
  security_ = std::make_unique<SecurityDescriptor>(access_);
  std::error_code ec;
  waiting_ = create_instance(true, ec);
  if (ec) {
    const bool taken = ec.value() == ERROR_ACCESS_DENIED || ec.value() == ERROR_PIPE_BUSY;
    throw TransportError(ICP_ERR_INVALID_ARG,
                         "cannot listen on pipe://" + name_ + ": " +
                             (taken ? std::string("the name is already in use by another server") : ec.message()));
  }
  open_ = true;
}

void PipeListener::async_accept(AcceptHandler handler) {
  if (!open_) {
    asio::post(executor_, [handler] { handler(asio::error::operation_aborted, std::nullopt, {}); });
    return;
  }
  std::error_code ec;
  if (!waiting_) waiting_ = create_instance(false, ec);
  if (ec) {
    asio::post(executor_, [handler, ec] { handler(ec, std::nullopt, {}); });
    return;
  }

  auto self = shared_from_this();
  asio::windows::overlapped_ptr op(
      executor_, asio::bind_executor(executor_, [self, handler](std::error_code e, std::size_t) {
        if (!self->open_ || e == asio::error::operation_aborted) {
          return handler(asio::error::operation_aborted, std::nullopt, {});
        }
        PipeStream stream = std::move(*self->waiting_);
        self->waiting_.reset();
        if (e) {   // the client went away before the connection completed
          std::error_code ignored;
          stream.close(ignored);
          return handler(e, std::nullopt, {});
        }
        const std::string peer = "pipe://" + self->name_ + pid_text(stream.native_handle());
        // Next instance at once, so new clients find a waiting pipe.
        std::error_code next_ec;
        self->waiting_ = self->create_instance(false, next_ec);
        handler({}, std::optional<PipeStream>(std::move(stream)), peer);
      }));

  const BOOL ok = ConnectNamedPipe(waiting_->native_handle(), op.get());
  const DWORD err = GetLastError();
  if (!ok && err == ERROR_IO_PENDING) {
    op.release();   // completes through the I/O completion port
  } else if (!ok && err == ERROR_PIPE_CONNECTED) {
    op.complete(std::error_code(), 0);   // the client connected before we waited
  } else if (!ok) {
    op.complete(std::error_code(static_cast<int>(err), asio::error::get_system_category()), 0);
  } else {
    op.release();   // completed at once; the completion packet still arrives
  }
}

void PipeListener::close() {
  open_ = false;
  if (waiting_) {
    std::error_code ignored;
    waiting_->close(ignored);   // a pending ConnectNamedPipe completes as aborted
  }
}

// ---- client ------------------------------------------------------------------------------

PipeStream connect_pipe(asio::io_context& io, const std::string& name,
                        std::optional<std::chrono::steady_clock::time_point> deadline) {
  using namespace std::chrono;
  const std::wstring path = pipe_path(name);
  const std::string target = "pipe://" + name;
  for (;;) {
    // kPipeClientAccess rather than GENERIC_WRITE: accounts admitted by
    // icp_server_set_pipe_access have no right to create instances.
    HANDLE h = CreateFileW(path.c_str(), kPipeClientAccess, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (h != INVALID_HANDLE_VALUE) return PipeStream(asio::make_strand(io), h);

    const std::error_code ec = last_error();
    switch (ec.value()) {
      case ERROR_PIPE_BUSY: {   // every instance in use: wait for one
        DWORD wait_ms = 100;
        if (deadline) {
          const auto left = duration_cast<milliseconds>(*deadline - steady_clock::now()).count();
          if (left <= 0) throw TransportError(ICP_ERR_TIMEOUT, "connect to " + target + " timed out (pipe busy)");
          wait_ms = static_cast<DWORD>(std::min<long long>(left, 100));
        }
        WaitNamedPipeW(path.c_str(), wait_ms);
        continue;
      }
      case ERROR_FILE_NOT_FOUND:
        throw TransportError(ICP_ERR_DISCONNECTED, "cannot connect to " + target + ": no server on this pipe");
      case ERROR_ACCESS_DENIED:
        throw TransportError(ICP_ERR_AUTH, "cannot connect to " + target +
                                               ": access denied (the server runs as another user)");
      default:
        throw TransportError(ICP_ERR_DISCONNECTED, "cannot connect to " + target + ": " + ec.message());
    }
  }
}

}  // namespace icp::transport

#endif  // _WIN32
