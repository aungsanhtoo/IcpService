// Phase 1, task 7: Windows named pipes (pipe://Name).

#ifdef _WIN32

#include "icpservice.h"
#include "transport/client.hpp"
#include "transport/pipe.hpp"
#include "transport/server.hpp"

#include <gtest/gtest.h>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <aclapi.h>
#include <sddl.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace icp::transport;
using icp::protocol::Frame;
using icp::protocol::FrameType;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

namespace {

// A new pipe name per test, so tests never meet each other's servers.
Endpoint unique_pipe() {
  static std::atomic<int> counter{0};
  return *parse_endpoint("pipe://IcpService.Test." + std::to_string(GetCurrentProcessId()) + "." +
                         std::to_string(++counter));
}

// "Echo" answers with the request, "Silent" never answers.
std::shared_ptr<Server> echo_server(const Endpoint& ep, ServerOptions options = {}) {
  auto server = Server::create(ep, std::move(options));
  server->start([](const std::shared_ptr<Session>& session, Frame&& frame) {
    if (frame.method == "Silent") return;
    Frame reply;
    reply.type = FrameType::Response;
    reply.request_id = frame.request_id;
    reply.payload = std::move(frame.payload);
    session->send(reply);
  });
  return server;
}

std::shared_ptr<Client> connect(const Endpoint& ep, std::string token = {}) {
  return Client::connect(ep, ClientOptions{std::move(token), "pipe-test"}, 5s);
}

template <typename Pred>
bool eventually(Pred pred, std::chrono::milliseconds limit = 3s) {
  const auto end = Clock::now() + limit;
  while (Clock::now() < end) {
    if (pred()) return true;
    std::this_thread::sleep_for(5ms);
  }
  return pred();
}

int status_of(const std::function<void()>& fn) {
  try {
    fn();
    return ICP_OK;
  } catch (const TransportError& ex) {
    return ex.status();
  }
}

}  // namespace

TEST(Pipe, RoundTrip) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  EXPECT_EQ(server->local_endpoint(), ep);
  auto client = connect(ep);
  const Bytes req = {1, 2, 3};
  const auto r = client->call("Echo", req, 2s);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.payload, req);
  EXPECT_EQ(server->session_count(), 1u);
}

TEST(Pipe, LargePayload) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  auto client = connect(ep);
  Bytes big(8 * 1024 * 1024);
  for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i * 13);
  const auto r = client->call("Echo", big, 10s);
  ASSERT_EQ(r.status, ICP_OK) << r.error;
  EXPECT_EQ(r.payload, big);
}

TEST(Pipe, ManyClientsConnectAtOnce) {
  // More clients than waiting instances: the rest wait for an instance (ERROR_PIPE_BUSY).
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  std::vector<std::future<int>> results;
  for (int t = 0; t < 16; ++t) {
    results.push_back(std::async(std::launch::async, [&, t] {
      auto c = connect(ep);
      int failures = 0;
      for (int i = 0; i < 50; ++i) {
        const Bytes req = {static_cast<std::uint8_t>(t), static_cast<std::uint8_t>(i)};
        const auto r = c->call("Echo", req, 5s);
        if (r.status != ICP_OK || r.payload != req) ++failures;
      }
      return failures;
    }));
  }
  for (auto& f : results) EXPECT_EQ(f.get(), 0);
}

TEST(Pipe, NoServerIsReportedAtOnce) {
  // Unlike TCP on Windows (about 2 s), a missing pipe fails immediately.
  const auto start = Clock::now();
  EXPECT_EQ(status_of([] { connect(unique_pipe()); }), ICP_ERR_DISCONNECTED);
  EXPECT_LT(Clock::now() - start, 500ms);
}

TEST(Pipe, NameInUseIsRefusedAndFreedAfterStop) {
  const auto ep = unique_pipe();
  auto first = echo_server(ep);
  auto second = Server::create(ep, {});
  try {
    second->start([](const std::shared_ptr<Session>&, Frame&&) {});
    FAIL() << "second server started on the same pipe name";
  } catch (const TransportError& ex) {
    EXPECT_EQ(ex.status(), ICP_ERR_INVALID_ARG);
    EXPECT_NE(std::string(ex.what()).find("already in use"), std::string::npos) << ex.what();
  }
  first->stop();
  first.reset();
  EXPECT_TRUE(eventually([&] {
    return status_of([&] { second->start([](const std::shared_ptr<Session>&, Frame&&) {}); }) == ICP_OK;
  }));
}

TEST(Pipe, ForeignPipeCannotBeTakenOver) {
  // Another program created the name first: the server must not join its pipe.
  const auto ep = unique_pipe();
  const std::wstring path = pipe_path(ep.pipe_name);
  HANDLE foreign = CreateNamedPipeW(path.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, PIPE_UNLIMITED_INSTANCES,
                                    4096, 4096, 0, nullptr);
  ASSERT_NE(foreign, INVALID_HANDLE_VALUE);
  auto server = Server::create(ep, {});
  EXPECT_EQ(status_of([&] { server->start([](const std::shared_ptr<Session>&, Frame&&) {}); }), ICP_ERR_INVALID_ARG);
  CloseHandle(foreign);
}

TEST(Pipe, OnlyTheCurrentUserAndSystemHaveAccess) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  HANDLE h = CreateFileW(pipe_path(ep.pipe_name).c_str(), GENERIC_READ | READ_CONTROL, 0, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE) << GetLastError();
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  ASSERT_EQ(GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd),
            static_cast<DWORD>(ERROR_SUCCESS));
  LPWSTR text = nullptr;
  ASSERT_TRUE(ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION,
                                                                   &text, nullptr));
  const std::wstring sddl = text;
  const int ace_count = dacl->AceCount;   // dacl points into sd: read it before freeing
  LocalFree(text);
  LocalFree(sd);
  CloseHandle(h);

  std::string ascii;   // SDDL is ASCII
  for (const wchar_t ch : sddl) ascii.push_back(static_cast<char>(ch));
  EXPECT_EQ(ace_count, 2) << ascii;
  EXPECT_NE(sddl.find(L"D:P"), std::wstring::npos);      // protected: nothing inherited
  EXPECT_NE(sddl.find(L";;;SY)"), std::wstring::npos);   // SYSTEM
  EXPECT_EQ(sddl.find(L";;;WD)"), std::wstring::npos);   // not Everyone
  EXPECT_EQ(sddl.find(L";;;AN)"), std::wstring::npos);   // not Anonymous
}

// The DACL of a running pipe as SDDL, and its number of ACEs.
std::pair<std::string, int> dacl_of(const Endpoint& ep) {
  HANDLE h = CreateFileW(pipe_path(ep.pipe_name).c_str(), GENERIC_READ | READ_CONTROL, 0, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  if (h == INVALID_HANDLE_VALUE) return {"open failed: " + std::to_string(GetLastError()), -1};
  PACL dacl = nullptr;
  PSECURITY_DESCRIPTOR sd = nullptr;
  GetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd);
  LPWSTR text = nullptr;
  ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &text, nullptr);
  std::string ascii;   // SDDL is ASCII
  for (const wchar_t* c = text; c && *c; ++c) ascii.push_back(static_cast<char>(*c));
  const int count = dacl ? dacl->AceCount : 0;
  LocalFree(text);
  LocalFree(sd);
  CloseHandle(h);
  return {ascii, count};
}

std::string lower(std::string text) {
  for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return text;
}

// Phase 4, task 2: icp_server_set_pipe_access.
TEST(PipeAccess, ListedAccountsAreClientsOnly) {
  const auto ep = unique_pipe();
  ServerOptions options;
  options.pipe_access = resolve_pipe_access(" BUILTIN\\Users ; S-1-5-32-544;");   // a name and a SID
  auto server = echo_server(ep, options);
  const auto [sddl, aces] = dacl_of(ep);
  EXPECT_EQ(aces, 4) << sddl;
  EXPECT_NE(sddl.find("D:P"), std::string::npos) << sddl;
  EXPECT_NE(lower(sddl).find("(a;;0x12019b;;;bu)"), std::string::npos) << sddl;   // Users: client rights
  EXPECT_NE(lower(sddl).find("(a;;0x12019b;;;ba)"), std::string::npos) << sddl;   // Administrators
  EXPECT_EQ(sddl.find(";;;WD)"), std::string::npos) << sddl;
  // The client rights lack FILE_CREATE_PIPE_INSTANCE (FILE_APPEND_DATA).
  EXPECT_EQ(kPipeClientAccess & FILE_CREATE_PIPE_INSTANCE, 0u);
  EXPECT_EQ(kPipeClientAccess | FILE_CREATE_PIPE_INSTANCE, static_cast<unsigned long>(FILE_GENERIC_READ | FILE_GENERIC_WRITE));
  auto client = connect(ep);   // the server's own user still connects
  EXPECT_EQ(client->call("Echo", Bytes{7}, 2s).payload, Bytes{7});
}

TEST(PipeAccess, CompleteDaclReplacesTheDefault) {
  const auto ep = unique_pipe();
  ServerOptions options;
  options.pipe_access = resolve_pipe_access("D:P(A;;GA;;;SY)(A;;GA;;;OW)(A;;0x12019b;;;IU)");
  auto server = echo_server(ep, options);
  const auto [sddl, aces] = dacl_of(ep);   // OW (owner rights) lets this process read it back
  EXPECT_EQ(aces, 3) << sddl;
  EXPECT_NE(lower(sddl).find(";;;iu)"), std::string::npos) << sddl;   // interactive users
}

TEST(PipeAccess, Errors) {
  EXPECT_EQ(status_of([] { resolve_pipe_access("NoSuchAccount.IcpService.Test"); }), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(status_of([] { resolve_pipe_access("D:(nonsense"); }), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(resolve_pipe_access("  ; "), "");

  const std::string pipe = "pipe://" + unique_pipe().pipe_name;
  icp_server* server = nullptr;
  ASSERT_EQ(icp_server_create(pipe.c_str(), nullptr, &server), ICP_OK);
  EXPECT_EQ(icp_server_set_pipe_access(server, "NoSuchAccount.IcpService.Test"), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("NoSuchAccount"), std::string::npos) << icp_last_error();
  EXPECT_EQ(icp_server_set_pipe_access(server, "BUILTIN\\Users"), ICP_OK);
  EXPECT_EQ(icp_server_set_pipe_access(server, nullptr), ICP_OK);   // back to the default
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  EXPECT_EQ(icp_server_set_pipe_access(server, "BUILTIN\\Users"), ICP_ERR_STATE);
  icp_server_destroy(server);

  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server), ICP_OK);
  EXPECT_EQ(icp_server_set_pipe_access(server, "BUILTIN\\Users"), ICP_ERR_INVALID_ARG);
  icp_server_destroy(server);
  EXPECT_EQ(icp_server_set_pipe_access(nullptr, ""), ICP_ERR_INVALID_ARG);
}

TEST(Pipe, TokenIsChecked) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep, ServerOptions{"secret"});
  // The error reply must arrive before the pipe closes, as over TCP.
  EXPECT_EQ(status_of([&] { connect(ep, "guess"); }), ICP_ERR_AUTH);
  EXPECT_EQ(status_of([&] { connect(ep); }), ICP_ERR_AUTH);
  auto good = connect(ep, "secret");
  EXPECT_EQ(good->call("Echo", Bytes{1}, 2s).status, ICP_OK);
}

TEST(Pipe, HandshakeTimeoutClosesSilentClients) {
  const auto ep = unique_pipe();
  ServerOptions options;
  options.handshake_timeout = 200ms;
  auto server = echo_server(ep, options);
  HANDLE h = CreateFileW(pipe_path(ep.pipe_name).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                         nullptr);
  ASSERT_NE(h, INVALID_HANDLE_VALUE);
  char buffer[64];
  DWORD read = 0;
  const auto start = Clock::now();
  const BOOL ok = ReadFile(h, buffer, sizeof buffer, &read, nullptr);   // blocks until closed
  EXPECT_FALSE(ok && read > 0);
  EXPECT_EQ(GetLastError(), static_cast<DWORD>(ERROR_BROKEN_PIPE));
  EXPECT_LT(Clock::now() - start, 2s);
  CloseHandle(h);
}

TEST(Pipe, ServerStopDisconnectsClients) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  auto client = connect(ep);
  auto waiting = std::async(std::launch::async, [&] { return client->call("Silent", {}, 5s).status; });
  ASSERT_TRUE(eventually([&] { return server->session_count() == 1; }));
  std::this_thread::sleep_for(50ms);
  server->stop();
  EXPECT_EQ(waiting.get(), ICP_ERR_DISCONNECTED);
  EXPECT_TRUE(eventually([&] { return !client->is_open(); }));
  EXPECT_EQ(status_of([&] { connect(ep); }), ICP_ERR_DISCONNECTED);   // no instance left
}

TEST(Pipe, ClientCloseIsSeenByTheServer) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  {
    auto client = connect(ep);
    ASSERT_TRUE(eventually([&] { return server->session_count() == 1; }));
    client->close();
  }
  EXPECT_TRUE(eventually([&] { return server->session_count() == 0; }));
}

TEST(Pipe, Latency) {
  const auto ep = unique_pipe();
  auto server = echo_server(ep);
  auto client = connect(ep);
  const Bytes req(64, 0x5a);
  for (int i = 0; i < 500; ++i) client->call("Echo", req, 2s);
  std::vector<double> us;
  for (int i = 0; i < 3000; ++i) {
    const auto t0 = Clock::now();
    const auto r = client->call("Echo", req, 2s);
    us.push_back(std::chrono::duration<double, std::micro>(Clock::now() - t0).count());
    ASSERT_EQ(r.status, ICP_OK);
  }
  std::sort(us.begin(), us.end());
  std::printf("[ latency  ] 64 B echo over named pipe: p50 %.0f us, p99 %.0f us\n", us[us.size() / 2],
              us[us.size() * 99 / 100]);
}

#else  // not Windows

// Named pipes are Windows only. Until the AF_UNIX transport (Phase 6), pipe:// is refused
// with a clear message on every path.

#include "icpservice.h"

#include <gtest/gtest.h>

#include <string>

TEST(Pipe, RefusedOutsideWindows) {
  // Refused where the endpoint is given: at create, by icp_listen and by the client.
  icp_server* server = reinterpret_cast<icp_server*>(1);
  EXPECT_EQ(icp_server_create("pipe://IcpService.Test", nullptr, &server), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(server, nullptr);
  EXPECT_NE(std::string(icp_last_error()).find("only available on Windows"), std::string::npos) << icp_last_error();
  EXPECT_EQ(icp_listen("pipe://IcpService.Test", 0), ICP_ERR_INVALID_ARG);

  icp_client* client = nullptr;
  EXPECT_EQ(icp_client_connect("pipe://IcpService.Test", nullptr, 1000, &client), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(client, nullptr);
  EXPECT_NE(std::string(icp_last_error()).find("only available on Windows"), std::string::npos) << icp_last_error();
}

TEST(PipeAccess, RefusedForTcpServers) {
  icp_server* server = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &server), ICP_OK);
  EXPECT_EQ(icp_server_set_pipe_access(server, "users"), ICP_ERR_INVALID_ARG);
  icp_server_destroy(server);
}

#endif  // _WIN32
