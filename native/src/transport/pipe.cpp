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

std::string pid_text(HANDLE pipe) {
  ULONG pid = 0;
  return GetNamedPipeClientProcessId(pipe, &pid) ? " (pid " + std::to_string(pid) + ")" : std::string();
}

}  // namespace

std::wstring pipe_path(const std::string& name) {
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()),
                                    nullptr, 0);
  if (n <= 0) throw TransportError(ICP_ERR_INVALID_ARG, "pipe name is not valid UTF-8");
  std::wstring wide(static_cast<std::size_t>(n), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, name.data(), static_cast<int>(name.size()), wide.data(), n);
  return L"\\\\.\\pipe\\" + wide;
}

// ---- listener ---------------------------------------------------------------------------

// DACL: full access for the current user and SYSTEM only; protected from inheritance.
struct PipeListener::SecurityDescriptor {
  SecurityDescriptor() {
    const std::wstring sddl = L"D:P(A;;GA;;;" + current_user_sid() + L")(A;;GA;;;SY)";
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
                                                   std::string name) {
  return std::shared_ptr<PipeListener>(new PipeListener(io, std::move(executor), std::move(name)));
}

PipeListener::PipeListener(asio::io_context& io, asio::any_io_executor executor, std::string name)
    : io_(io), executor_(std::move(executor)), name_(std::move(name)), path_(pipe_path(name_)) {}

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
  security_ = std::make_unique<SecurityDescriptor>();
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
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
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
