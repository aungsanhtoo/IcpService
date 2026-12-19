// Phase 5, task 2: the caller's name in a handler (certificate over tls://, Windows account
// over pipe://, none over tcp://), the origin of a call chain, per-method permissions
// (exact names, prefixes, "*", case, removal, the default server), the audit log, and
// icp_set_require_tls. Certificates: tools/icpcert.py test-pki (ctest fixture tls.pki).

#include "icpservice.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace std::chrono_literals;

namespace {

const std::string kPki = ICP_TEST_PKI;

std::string pki(const std::string& file) { return kPki + "/" + file; }

struct Tls {
  std::string ca, cert, key;
  icp_tls_config config{};
  explicit Tls(const std::string& name) : ca(pki("ca.pem")), cert(pki(name + ".pem")), key(pki(name + ".key")) {}
  const icp_tls_config* get() {
    config.struct_size = sizeof(icp_tls_config);
    config.ca_file = ca.c_str();
    config.cert_file = cert.c_str();
    config.key_file = key.c_str();
    return &config;
  }
};

bool have_pki() { return std::filesystem::exists(pki("ca.pem")); }

// What the last handler saw.
std::mutex g_mutex;
std::string g_caller;
std::string g_origin;
std::atomic<int> g_runs{0};

// Replies "<caller>|<origin>".
int whoami(const uint8_t*, size_t, icp_reply* reply, void*) {
  char caller[512];
  char origin[512];
  if (icp_context_caller(nullptr, caller, sizeof caller, origin, sizeof origin) != ICP_OK)
    return icp_reply_error(reply, icp_last_error());
  ++g_runs;
  {
    std::lock_guard lock(g_mutex);
    g_caller = caller;
    g_origin = origin;
  }
  const std::string text = std::string(caller) + "|" + origin;
  return icp_reply_set(reply, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

// Calls Whoami on the client in user_data and replies with its answer.
int forward(const uint8_t*, size_t, icp_reply* reply, void* user_data) {
  uint8_t* resp = nullptr;
  size_t len = 0;
  const int rc = icp_client_call(static_cast<icp_client*>(user_data), "Whoami", nullptr, 0, &resp, &len, 5000);
  if (rc != ICP_OK) return icp_reply_error(reply, icp_last_error());
  const int set = icp_reply_set(reply, resp, len);
  icp_buffer_free(resp);
  return set;
}

// Calls 'method'; returns the status, the reply text (or error message) in 'text'.
int call(icp_client* client, const char* method, std::string* text = nullptr) {
  uint8_t* resp = nullptr;
  size_t len = 0;
  const int rc = icp_client_call(client, method, nullptr, 0, &resp, &len, 5000);
  if (text) *text = rc == ICP_OK ? std::string(reinterpret_cast<char*>(resp), len) : std::string(icp_last_error());
  icp_buffer_free(resp);
  return rc;
}

class Servers : public ::testing::Test {
 protected:
  void TearDown() override {
    for (auto* c : clients_) icp_client_destroy(c);
    for (auto* s : servers_) icp_server_destroy(s);
  }
  // A server with Whoami and the given more method names (all Whoami); not started.
  icp_server* make(const char* endpoint, std::vector<std::string> more = {}) {
    icp_server* s = nullptr;
    EXPECT_EQ(icp_server_create(endpoint, nullptr, &s), ICP_OK) << icp_last_error();
    EXPECT_EQ(icp_server_register(s, "Whoami", whoami, nullptr), ICP_OK);
    for (const auto& m : more) EXPECT_EQ(icp_server_register(s, m.c_str(), whoami, nullptr), ICP_OK);
    servers_.push_back(s);
    return s;
  }
  icp_server* start_tls(std::vector<std::string> more = {}) {
    icp_server* s = make("tls://127.0.0.1:0", std::move(more));
    EXPECT_EQ(icp_server_set_tls(s, Tls("server").get()), ICP_OK) << icp_last_error();
    EXPECT_EQ(icp_server_start(s, 2), ICP_OK) << icp_last_error();
    return s;
  }
  icp_client* connect_tls(icp_server* s, const std::string& name) {
    icp_client* c = nullptr;
    EXPECT_EQ(icp_client_connect_tls(icp_server_endpoint(s), Tls(name).get(), nullptr, 5000, &c), ICP_OK)
        << icp_last_error();
    if (c) clients_.push_back(c);
    return c;
  }
  icp_client* connect(icp_server* s) {
    icp_client* c = nullptr;
    EXPECT_EQ(icp_client_connect(icp_server_endpoint(s), nullptr, 5000, &c), ICP_OK) << icp_last_error();
    if (c) clients_.push_back(c);
    return c;
  }
  std::vector<icp_server*> servers_;
  std::vector<icp_client*> clients_;
};

std::mutex g_log_mutex;
std::vector<std::pair<int, std::string>> g_log;

void collect(int level, const char* msg, void*) {
  std::lock_guard lock(g_log_mutex);
  g_log.emplace_back(level, msg);
}

bool logged(int level, const std::string& part) {
  for (int i = 0; i < 100; ++i) {
    {
      std::lock_guard lock(g_log_mutex);
      for (const auto& [l, m] : g_log)
        if (l == level && m.find(part) != std::string::npos) return true;
    }
    std::this_thread::sleep_for(20ms);
  }
  return false;
}

}  // namespace

TEST_F(Servers, CallerOverTls) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  auto* server = start_tls();
  std::string text;
  ASSERT_EQ(call(connect_tls(server, "pc-a"), "Whoami", &text), ICP_OK) << text;
  EXPECT_EQ(text, "pc-a|pc-a");   // the first caller of its own chain
  ASSERT_EQ(call(connect_tls(server, "pc-b"), "Whoami", &text), ICP_OK) << text;
  EXPECT_EQ(text, "pc-b|pc-b");
}

TEST_F(Servers, NoCallerOverTcp) {
  icp_server* server = make("tcp://127.0.0.1:0");
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  std::string text;
  ASSERT_EQ(call(connect(server), "Whoami", &text), ICP_OK) << text;
  EXPECT_EQ(text, "|");
}

#ifdef _WIN32
TEST_F(Servers, CallerOverPipeIsTheWindowsAccount) {
  const std::string pipe = "pipe://icp-test-caller-" + std::to_string(GetCurrentProcessId());
  icp_server* server = make(pipe.c_str());
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK) << icp_last_error();
  std::string text;
  ASSERT_EQ(call(connect(server), "Whoami", &text), ICP_OK) << text;
  char user[257];
  DWORD size = sizeof user;
  ASSERT_TRUE(GetUserNameA(user, &size));
  // "DOMAIN\user" (or "PC\user"): this process's own account.
  const std::string caller = text.substr(0, text.find('|'));
  const auto slash = caller.find('\\');
  ASSERT_NE(slash, std::string::npos) << caller;
  EXPECT_EQ(_stricmp(caller.substr(slash + 1).c_str(), user), 0) << caller << " vs " << user;
  EXPECT_EQ(text, caller + "|" + caller);
}
#endif

TEST_F(Servers, OriginTravelsDownTheChain) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  // pc-a calls A; A's handler calls B with the certificate pc-b. B sees caller pc-b,
  // origin pc-a.
  auto* b = start_tls();
  icp_client* to_b = connect_tls(b, "pc-b");
  icp_server* a = make("tls://127.0.0.1:0");
  ASSERT_EQ(icp_server_register(a, "Forward", forward, to_b), ICP_OK);
  ASSERT_EQ(icp_server_set_tls(a, Tls("server").get()), ICP_OK);
  ASSERT_EQ(icp_server_start(a, 2), ICP_OK);
  std::string text;
  ASSERT_EQ(call(connect_tls(a, "pc-a"), "Forward", &text), ICP_OK) << text;
  EXPECT_EQ(text, "pc-b|pc-a");
}

TEST_F(Servers, CallerOutsideAHandler) {
  char caller[64] = "x";
  EXPECT_EQ(icp_context_caller(nullptr, caller, sizeof caller, nullptr, 0), ICP_ERR_STATE);
  EXPECT_STREQ(caller, "");
  EXPECT_EQ(icp_context_caller(nullptr, caller, 0, nullptr, 0), ICP_ERR_INVALID_ARG);
  // A context made outside any chain has no caller.
  icp_context* ctx = icp_context_create(-1);
  ASSERT_NE(ctx, nullptr);
  char origin[64] = "x";
  EXPECT_EQ(icp_context_caller(ctx, caller, sizeof caller, origin, sizeof origin), ICP_OK);
  EXPECT_STREQ(caller, "");
  EXPECT_STREQ(origin, "");
  icp_context_free(ctx);
}

int short_buffer(const uint8_t*, size_t, icp_reply* reply, void*) {
  char caller[3] = "x";   // "pc-a" needs 5 bytes
  const int rc = icp_context_caller(nullptr, caller, sizeof caller, nullptr, 0);
  const std::string text = std::to_string(rc) + "|" + caller + "|" + icp_last_error();
  return icp_reply_set(reply, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

TEST_F(Servers, NameIsNeverCut) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  auto* server = make("tls://127.0.0.1:0");
  ASSERT_EQ(icp_server_register(server, "Short", short_buffer, nullptr), ICP_OK);
  ASSERT_EQ(icp_server_set_tls(server, Tls("server").get()), ICP_OK);
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  std::string text;
  ASSERT_EQ(call(connect_tls(server, "pc-a"), "Short", &text), ICP_OK);
  EXPECT_EQ(text.rfind(std::to_string(ICP_ERR_INVALID_ARG) + "||", 0), 0u) << text;   // empty, not "pc"
  EXPECT_NE(text.find("needs 5 bytes"), std::string::npos) << text;
}

TEST_F(Servers, Permissions) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  auto* server = start_tls({"Move", "Motion.Home", "Motion.Stop", "Status", "Reset"});
  ASSERT_EQ(icp_server_allow(server, "Move", "pc-a"), ICP_OK);
  ASSERT_EQ(icp_server_allow(server, "Motion.*", "PC-B, pc-a"), ICP_OK);   // case does not matter
  ASSERT_EQ(icp_server_allow(server, "Motion.Stop", "*"), ICP_OK);          // exact before prefix
  ASSERT_EQ(icp_server_allow(server, "Reset", ""), ICP_OK);                 // nobody
  icp_client* a = connect_tls(server, "pc-a");
  icp_client* b = connect_tls(server, "pc-b");
  std::string text;

  EXPECT_EQ(call(a, "Move"), ICP_OK);
  g_runs = 0;
  EXPECT_EQ(call(b, "Move", &text), ICP_ERR_AUTH);
  EXPECT_NE(text.find("caller 'pc-b' may not call 'Move'"), std::string::npos) << text;
  EXPECT_EQ(g_runs.load(), 0);   // the handler did not run
  EXPECT_EQ(call(a, "Motion.Home"), ICP_OK);
  EXPECT_EQ(call(b, "Motion.Home"), ICP_OK);
  EXPECT_EQ(call(b, "Motion.Stop"), ICP_OK);
  EXPECT_EQ(call(a, "Reset"), ICP_ERR_AUTH);
  EXPECT_EQ(call(a, "Status"), ICP_OK);   // no rule: open

  // "*" covers every method without a more specific rule.
  ASSERT_EQ(icp_server_allow(server, "*", "pc-a"), ICP_OK);
  EXPECT_EQ(call(b, "Status"), ICP_ERR_AUTH);
  EXPECT_EQ(call(b, "Motion.Home"), ICP_OK);   // its prefix rule is more specific
  EXPECT_EQ(call(a, "Status"), ICP_OK);

  // NULL removes a rule.
  ASSERT_EQ(icp_server_allow(server, "*", nullptr), ICP_OK);
  ASSERT_EQ(icp_server_allow(server, "Move", nullptr), ICP_OK);
  EXPECT_EQ(call(b, "Status"), ICP_OK);
  EXPECT_EQ(call(b, "Move"), ICP_OK);

  // An unknown method is still NOT_FOUND, whatever the rules.
  EXPECT_EQ(call(b, "Nothing"), ICP_ERR_NOT_FOUND);
}

TEST_F(Servers, PlainTcpCallersHaveNoName) {
  icp_server* server = make("tcp://127.0.0.1:0", {"Move"});
  ASSERT_EQ(icp_server_allow(server, "Move", "*"), ICP_OK);
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  icp_client* c = connect(server);
  std::string text;
  EXPECT_EQ(call(c, "Move", &text), ICP_ERR_AUTH);
  EXPECT_NE(text.find("needs a verified caller"), std::string::npos) << text;
  EXPECT_EQ(call(c, "Whoami"), ICP_OK);
  // Notifications to a denied method are dropped (nobody to tell).
  g_runs = 0;
  EXPECT_EQ(icp_client_notify(c, "Move", nullptr, 0), ICP_OK);
  EXPECT_EQ(call(c, "Whoami"), ICP_OK);   // after the notification on the same connection
  EXPECT_EQ(g_runs.load(), 1);
}

TEST_F(Servers, InvalidRules) {
  icp_server* server = make("tcp://127.0.0.1:0");
  EXPECT_EQ(icp_server_allow(server, "", "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_allow(server, "Mo*tion", "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("'*' may only end"), std::string::npos) << icp_last_error();
  EXPECT_EQ(icp_server_allow(server, "#0000000000000001.Get", "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_allow(server, std::string(1100, 'm').c_str(), "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_allow(server, nullptr, "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_server_allow(nullptr, "Move", "pc-a"), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_allow("Mo*tion", "pc-a"), ICP_ERR_INVALID_ARG);
  // After start too.
  ASSERT_EQ(icp_server_start(server, 1), ICP_OK);
  EXPECT_EQ(icp_server_allow(server, "Whoami", ""), ICP_OK);
  EXPECT_EQ(call(connect(server), "Whoami"), ICP_ERR_AUTH);
}

TEST(DefaultServer, AllowBeforeAndAfterListen) {
  ASSERT_EQ(icp_serve("Whoami", whoami, nullptr), ICP_OK);
  ASSERT_EQ(icp_allow("*", "*"), ICP_OK);   // before listen: kept until listen
  ASSERT_EQ(icp_listen("tcp://127.0.0.1:0", 1), ICP_OK) << icp_last_error();
  const std::string peer = icp_listen_endpoint();
  EXPECT_EQ(icp_call(peer.c_str(), "Whoami", nullptr, 0, 5000, nullptr, nullptr), ICP_ERR_AUTH);
  ASSERT_EQ(icp_allow("*", nullptr), ICP_OK);   // after listen: at once
  EXPECT_EQ(icp_call(peer.c_str(), "Whoami", nullptr, 0, 5000, nullptr, nullptr), ICP_OK) << icp_last_error();
  icp_shutdown();
  EXPECT_EQ(icp_allow("*", nullptr), ICP_ERR_STATE);
}

TEST_F(Servers, AuditLog) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  icp_set_logger(collect, ICP_LOG_INFO, nullptr);
  auto* server = start_tls({"Move"});
  ASSERT_EQ(icp_server_allow(server, "Move", "pc-a"), ICP_OK);
  icp_client* b = connect_tls(server, "pc-b");
  EXPECT_TRUE(logged(ICP_LOG_INFO, "audit: connect peer=tls://127.0.0.1:"));
  EXPECT_TRUE(logged(ICP_LOG_INFO, " caller=pc-b"));
  EXPECT_EQ(call(b, "Move"), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "caller=pc-b method=Move reason=\"caller 'pc-b' may not call 'Move'\""));
  EXPECT_TRUE(logged(ICP_LOG_WARN, "audit: denied peer=tls://127.0.0.1:"));
  icp_client_destroy(b);
  clients_.clear();
  EXPECT_TRUE(logged(ICP_LOG_INFO, "audit: disconnect peer=tls://127.0.0.1:"));
  // A refused connection: the certificate of another CA.
  icp_client* rogue = nullptr;
  Tls x("rogue/pc-x");
  EXPECT_EQ(icp_client_connect_tls(icp_server_endpoint(server), x.get(), nullptr, 5000, &rogue), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "audit: refused peer=tls://127.0.0.1:"));
  icp_set_logger(nullptr, 0, nullptr);
  // Never a payload: nothing logged carries the reply text of Whoami.
  std::lock_guard lock(g_log_mutex);
  for (const auto& [l, m] : g_log) EXPECT_EQ(m.find("pc-b|pc-b"), std::string::npos) << m;
}

TEST(RequireTls, RefusesPlainTcpOnTheNetwork) {
  ASSERT_EQ(icp_set_require_tls(1), ICP_OK);
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tcp://0.0.0.0:0", nullptr, &s), ICP_OK);
  EXPECT_EQ(icp_server_start(s, 1), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("icp_set_require_tls"), std::string::npos) << icp_last_error();
  icp_server_destroy(s);
  // Loopback stays allowed, and so are its clients.
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  ASSERT_EQ(icp_server_start(s, 1), ICP_OK);
  icp_client* c = nullptr;
  ASSERT_EQ(icp_client_connect(icp_server_endpoint(s), nullptr, 5000, &c), ICP_OK);
  icp_client_destroy(c);
  icp_server_destroy(s);
  // A client to a network address is refused before it connects (TEST-NET-1, RFC 5737).
  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(icp_client_connect("tcp://192.0.2.1:9", nullptr, 5000, &c), ICP_ERR_INVALID_ARG);
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1s);
  EXPECT_EQ(icp_call("tcp://192.0.2.1:9", "Whoami", nullptr, 0, 5000, nullptr, nullptr), ICP_ERR_INVALID_ARG);
  // Off again: the network server starts (with its warning).
  ASSERT_EQ(icp_set_require_tls(0), ICP_OK);
  ASSERT_EQ(icp_server_create("tcp://0.0.0.0:0", nullptr, &s), ICP_OK);
  EXPECT_EQ(icp_server_start(s, 1), ICP_OK) << icp_last_error();
  icp_server_destroy(s);
  icp_shutdown();
}

TEST(RequireTls, TlsOnTheNetworkIsFine) {
  if (!have_pki()) GTEST_SKIP() << "no test certificates in " << kPki;
  ASSERT_EQ(icp_set_require_tls(1), ICP_OK);
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tls://0.0.0.0:0", nullptr, &s), ICP_OK);
  ASSERT_EQ(icp_server_set_tls(s, Tls("server").get()), ICP_OK);
  EXPECT_EQ(icp_server_start(s, 1), ICP_OK) << icp_last_error();
  icp_server_destroy(s);
  icp_set_require_tls(0);
}
