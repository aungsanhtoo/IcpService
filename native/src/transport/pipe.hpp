// pipe.hpp - Windows named pipes: pipe://Name is \\.\pipe\Name (report Section 6.1).
//
// Security:
//   - Only the user running the server (and SYSTEM) may connect: the pipe has a DACL with
//     just these two. Other users get "access denied" before any byte is exchanged.
//     icp_server_set_pipe_access (Phase 4) admits more accounts, as clients only: they get
//     kPipeClientAccess, which does not include creating pipe instances, so they cannot
//     pose as the server. A complete SDDL string replaces the DACL instead.
//   - Remote clients are rejected (PIPE_REJECT_REMOTE_CLIENTS): pipes are for this PC only.
//   - The first instance is created with FILE_FLAG_FIRST_PIPE_INSTANCE, so a server cannot
//     start on a name that another process already owns (no pipe squatting by others).
//   - Clients open the pipe with SECURITY_IDENTIFICATION: a server can identify but never
//     impersonate its clients.
//   - The auth token handshake runs on top, exactly as over TCP.
#pragma once

#ifdef _WIN32

#include <asio/any_io_executor.hpp>
#include <asio/io_context.hpp>
#include <asio/windows/stream_handle.hpp>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <system_error>

namespace icp::transport {

using PipeStream = asio::windows::stream_handle;

// "\\.\pipe\<name>" as UTF-16. Throws TransportError(ICP_ERR_INVALID_ARG) for invalid UTF-8.
std::wstring pipe_path(const std::string& name);

// What a client may do on a pipe: read and write data and attributes, but not create
// instances (FILE_GENERIC_READ | FILE_GENERIC_WRITE without FILE_APPEND_DATA, which is
// FILE_CREATE_PIPE_INSTANCE on a pipe). Clients ask for exactly this.
inline constexpr unsigned long kPipeClientAccess = 0x0012019B;

// The access for icp_server_set_pipe_access, checked and resolved now: account names
// separated by ';' become ACEs "(A;;0x12019b;;;<SID>)..." added to the default DACL; a
// string starting with "D:" is a complete DACL, used as given. "" : the default.
// Throws TransportError(ICP_ERR_INVALID_ARG) for an unknown account or invalid SDDL.
std::string resolve_pipe_access(const std::string& accounts);

// The listening side: keeps one pipe instance waiting for the next client.
class PipeListener : public std::enable_shared_from_this<PipeListener> {
 public:
  // The stream is set when error_code is clear.
  using AcceptHandler = std::function<void(std::error_code, std::optional<PipeStream>, std::string peer)>;

  // 'executor' serializes accept and close (the server's acceptor strand).
  // 'access': from resolve_pipe_access ("" : the server's user and SYSTEM only).
  static std::shared_ptr<PipeListener> create(asio::io_context& io, asio::any_io_executor executor,
                                              std::string name, std::string access = {});
  ~PipeListener();

  // Creates the first instance. Throws TransportError: ICP_ERR_INVALID_ARG if the name is
  // already in use by another server.
  void open();

  // On the executor: waits for a client. The accepted stream runs on its own strand. After
  // close(), completes with asio::error::operation_aborted.
  void async_accept(AcceptHandler handler);

  // On the executor: closes the waiting instance; connected streams are not affected.
  void close();

  bool is_open() const { return open_; }

 private:
  struct SecurityDescriptor;

  PipeListener(asio::io_context& io, asio::any_io_executor executor, std::string name, std::string access);
  std::optional<PipeStream> create_instance(bool first, std::error_code& ec);

  asio::io_context& io_;
  asio::any_io_executor executor_;
  std::string name_;
  std::wstring path_;
  std::string access_;
  std::unique_ptr<SecurityDescriptor> security_;
  std::optional<PipeStream> waiting_;   // the instance clients connect to next
  bool open_ = false;
};

// The Windows account of the client of a server pipe ("PC1\alice", "NT AUTHORITY\SYSTEM"),
// or "" if it cannot be read. Impersonates the client at identification level for a moment:
// call it on the pipe's strand after data was read from it.
std::string pipe_client_account(void* pipe);

// Opens a pipe as a client, on a new strand. Waits while every instance is busy, until
// the deadline (none: no limit). Throws TransportError: ICP_ERR_DISCONNECTED (no server),
// ICP_ERR_AUTH (access denied), ICP_ERR_TIMEOUT.
PipeStream connect_pipe(asio::io_context& io, const std::string& name,
                        std::optional<std::chrono::steady_clock::time_point> deadline);

}  // namespace icp::transport

#endif  // _WIN32
