// Phase 5, task 1: tls:// endpoints. Mutual TLS 1.3 with certificates of a private CA:
// round trips, refused certificates (other CA, revoked, expired, not on the allowlist),
// the server's name, files that cannot be used, tokens on top, the one-line calls, the log,
// and plain TCP peers that meet a TLS server. Certificates: tools/icpcert.py test-pki,
// made by the ctest fixture tls.pki into ICP_TEST_PKI.

#include "icpservice.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

const std::string kPki = ICP_TEST_PKI;

std::string pki(const std::string& file) { return kPki + "/" + file; }

// A configuration for the test certificate 'name' (server, pc-a, rogue/pc-x, ...).
struct Tls {
  std::string ca, cert, key, password, crl, peers;
  icp_tls_config config{};

  explicit Tls(const std::string& name, const std::string& ca_file = "ca.pem") {
    ca = pki(ca_file);
    cert = pki(name + ".pem");
    key = pki(name + ".key");
  }
  Tls& with_peers(std::string p) { peers = std::move(p); return *this; }
  Tls& with_crl() { crl = pki("crl.pem"); return *this; }
  Tls& with_password(std::string p) { password = std::move(p); return *this; }
  const icp_tls_config* get() {
    config.struct_size = sizeof(icp_tls_config);
    config.ca_file = ca.c_str();
    config.cert_file = cert.c_str();
    config.key_file = key.c_str();
    config.key_password = password.empty() ? nullptr : password.c_str();
    config.crl_file = crl.empty() ? nullptr : crl.c_str();
    config.peers = peers.empty() ? nullptr : peers.c_str();
    return &config;
  }
};

int echo(const uint8_t* req, size_t len, icp_reply* reply, void*) { return icp_reply_set(reply, req, len); }

std::string call_text(icp_client* client, const std::string& text, int* status = nullptr) {
  uint8_t* resp = nullptr;
  size_t len = 0;
  const int rc = icp_client_call(client, "Echo", reinterpret_cast<const uint8_t*>(text.data()), text.size(), &resp,
                                 &len, 5000);
  if (status) *status = rc;
  std::string out = rc == ICP_OK && resp ? std::string(reinterpret_cast<char*>(resp), len) : std::string();
  icp_buffer_free(resp);
  return out;
}

class TlsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    if (!std::filesystem::exists(pki("ca.pem"))) GTEST_SKIP() << "no test certificates in " << kPki;
  }
  void TearDown() override {
    for (auto* c : clients_) icp_client_destroy(c);
    if (server_) icp_server_destroy(server_);
  }
  // Starts a tls:// server with 'tls' (and 'token').
  void start(Tls tls, const char* token = nullptr, const char* endpoint = "tls://127.0.0.1:0") {
    ASSERT_EQ(icp_server_create(endpoint, token, &server_), ICP_OK);
    ASSERT_EQ(icp_server_register(server_, "Echo", echo, nullptr), ICP_OK);
    ASSERT_EQ(icp_server_set_tls(server_, tls.get()), ICP_OK) << icp_last_error();
    ASSERT_EQ(icp_server_start(server_, 2), ICP_OK) << icp_last_error();
    endpoint_ = icp_server_endpoint(server_);
  }
  // Connects with 'tls'; returns the status, the error text in error_.
  int connect(Tls tls, icp_client** out = nullptr, const char* token = nullptr, std::string endpoint = {}) {
    icp_client* c = nullptr;
    const int rc = icp_client_connect_tls((endpoint.empty() ? endpoint_ : endpoint).c_str(), tls.get(), token, 5000, &c);
    error_ = icp_last_error();
    if (c) clients_.push_back(c);
    if (out) *out = c;
    return rc;
  }
  std::string port() const { return endpoint_.substr(endpoint_.rfind(':') + 1); }

  icp_server* server_ = nullptr;
  std::vector<icp_client*> clients_;
  std::string endpoint_;
  std::string error_;
};

}  // namespace

TEST_F(TlsTest, RoundTrip) {
  start(Tls("server"));
  EXPECT_EQ(endpoint_.rfind("tls://127.0.0.1:", 0), 0u) << endpoint_;
  icp_client* client = nullptr;
  ASSERT_EQ(connect(Tls("pc-a"), &client), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "hello over TLS"), "hello over TLS");
  const std::string big(1 << 20, 'x');   // records are 16 KB: a large message spans many
  EXPECT_EQ(call_text(client, big), big);
  // The server's certificate also carries "localhost".
  ASSERT_EQ(connect(Tls("pc-b"), &client, nullptr, "tls://localhost:" + port()), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "by name"), "by name");
}

TEST_F(TlsTest, ConfigurationErrors) {
  icp_server* s = nullptr;
  // A tls:// server without TLS does not start; TLS on a tcp:// server is refused.
  ASSERT_EQ(icp_server_create("tls://127.0.0.1:0", nullptr, &s), ICP_OK);
  EXPECT_EQ(icp_server_start(s, 1), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("TLS configuration"), std::string::npos) << icp_last_error();
  icp_server_destroy(s);
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  Tls tls("server");
  EXPECT_EQ(icp_server_set_tls(s, tls.get()), ICP_ERR_INVALID_ARG);
  icp_server_destroy(s);
  // After start: ICP_ERR_STATE.
  start(Tls("server"));
  EXPECT_EQ(icp_server_set_tls(server_, tls.get()), ICP_ERR_STATE);
  // Clients: tls:// needs the TLS connect, and the TLS connect needs tls://.
  icp_client* c = nullptr;
  EXPECT_EQ(icp_client_connect(endpoint_.c_str(), nullptr, 2000, &c), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(connect(Tls("pc-a"), nullptr, nullptr, "tcp://127.0.0.1:" + port()), ICP_ERR_INVALID_ARG);
  // NULL and too small configurations.
  EXPECT_EQ(icp_client_connect_tls(endpoint_.c_str(), nullptr, nullptr, 2000, &c), ICP_ERR_INVALID_ARG);
  Tls small("pc-a");
  small.get();
  small.config.struct_size = 8;
  EXPECT_EQ(icp_client_connect_tls(endpoint_.c_str(), &small.config, nullptr, 2000, &c), ICP_ERR_INVALID_ARG);
  EXPECT_NE(std::string(icp_last_error()).find("struct_size"), std::string::npos);
}

TEST_F(TlsTest, FilesThatCannotBeUsed) {
  start(Tls("server"));
  Tls missing("nobody");
  EXPECT_EQ(connect(missing), ICP_ERR_INVALID_ARG);
  EXPECT_NE(error_.find("nobody.pem"), std::string::npos) << error_;
  Tls mismatch("pc-a");
  mismatch.key = pki("pc-b.key");
  EXPECT_EQ(connect(mismatch), ICP_ERR_INVALID_ARG);
  EXPECT_NE(error_.find("does not belong"), std::string::npos) << error_;
  Tls not_pem("pc-a");
  not_pem.ca = pki("index.json");
  EXPECT_EQ(connect(not_pem), ICP_ERR_INVALID_ARG);
  EXPECT_NE(error_.find("index.json"), std::string::npos) << error_;
  // An encrypted key: the right password works, a wrong or missing one is reported.
  EXPECT_EQ(connect(Tls("protected").with_password("secret")), ICP_OK) << error_;
  EXPECT_EQ(connect(Tls("protected").with_password("wrong")), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(connect(Tls("protected")), ICP_ERR_INVALID_ARG);
  EXPECT_NE(error_.find("protected.key"), std::string::npos) << error_;
}

TEST_F(TlsTest, ClientOfAnotherCaIsRefused) {
  start(Tls("server"));
  EXPECT_EQ(connect(Tls("rogue/pc-x", "rogue/ca.pem")), ICP_ERR_AUTH) << error_;
  // A client that trusts the server but presents another CA's certificate.
  Tls mixed("rogue/pc-x");
  EXPECT_EQ(connect(mixed), ICP_ERR_AUTH) << error_;
  icp_client* ok = nullptr;
  EXPECT_EQ(connect(Tls("pc-a"), &ok), ICP_OK) << error_;
}

TEST_F(TlsTest, ServerOfAnotherCaIsRefused) {
  start(Tls("rogue/pc-x"));
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("TLS"), std::string::npos) << error_;
}

TEST_F(TlsTest, RevokedCertificate) {
  // Without the revocation list the server cannot know.
  start(Tls("server"));
  EXPECT_EQ(connect(Tls("pc-lost")), ICP_OK) << error_;
  icp_server_destroy(server_);
  server_ = nullptr;
  start(Tls("server").with_crl());
  EXPECT_EQ(connect(Tls("pc-lost")), ICP_ERR_AUTH) << error_;
  EXPECT_EQ(connect(Tls("pc-a")), ICP_OK) << error_;
}

TEST_F(TlsTest, ExpiredCertificate) {
  start(Tls("server"));
  EXPECT_EQ(connect(Tls("expired")), ICP_ERR_AUTH) << error_;
}

TEST_F(TlsTest, AllowlistOfTheServer) {
  start(Tls("server").with_peers("pc-a; pc-c"));
  icp_client* client = nullptr;
  ASSERT_EQ(connect(Tls("pc-a"), &client), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "allowed"), "allowed");
  EXPECT_EQ(connect(Tls("pc-b")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("'pc-b' is not allowed"), std::string::npos) << error_;
}

TEST_F(TlsTest, NameOfTheServer) {
  start(Tls("server"));
  // By default the host of the endpoint must be in the server's certificate (RoundTrip:
  // 127.0.0.1 and localhost). Expected names replace the host.
  EXPECT_EQ(connect(Tls("pc-a").with_peers("server")), ICP_OK) << error_;
  EXPECT_EQ(connect(Tls("pc-a").with_peers("motion-pc")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("motion-pc"), std::string::npos) << error_;
  // The certificate of pc-b is valid, but it is not the server's.
  icp_server_destroy(server_);
  server_ = nullptr;
  start(Tls("pc-b"));
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("not issued to '127.0.0.1'"), std::string::npos) << error_;
}

TEST_F(TlsTest, TokenStillRequired) {
  start(Tls("server"), "s3cret");
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("token"), std::string::npos) << error_;
  icp_client* client = nullptr;
  ASSERT_EQ(connect(Tls("pc-a"), &client, "s3cret"), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "both"), "both");
}

TEST_F(TlsTest, PlainPeersDoNotMeetTls) {
  start(Tls("server"));
  // A plain TCP client at a TLS port: the server sees no TLS handshake.
  icp_client* c = nullptr;
  const std::string plain = "tcp://127.0.0.1:" + port();
  const int rc = icp_client_connect(plain.c_str(), nullptr, 1500, &c);
  EXPECT_NE(rc, ICP_OK);
  if (c) icp_client_destroy(c);
  // A TLS client at a plain TCP server: no TLS reply.
  icp_server* s = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &s), ICP_OK);
  ASSERT_EQ(icp_server_start(s, 1), ICP_OK);
  const std::string ep = icp_server_endpoint(s);
  EXPECT_NE(connect(Tls("pc-a"), nullptr, nullptr, "tls://127.0.0.1:" + ep.substr(ep.rfind(':') + 1)), ICP_OK);
  icp_server_destroy(s);
}

TEST_F(TlsTest, ReconnectKeepsTls) {
  start(Tls("server"));
  icp_client* client = nullptr;
  ASSERT_EQ(connect(Tls("pc-a"), &client), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "one"), "one");
  // The server closes every connection by stopping; a new one on the same port follows.
  const std::string endpoint = endpoint_;
  icp_server_destroy(server_);
  server_ = nullptr;
  int status = ICP_OK;
  EXPECT_EQ(call_text(client, "gone", &status), "");
  EXPECT_NE(status, ICP_OK);
  for (int attempt = 0; attempt < 50 && !server_; ++attempt) {
    icp_server* s = nullptr;
    ASSERT_EQ(icp_server_create(endpoint.c_str(), nullptr, &s), ICP_OK);
    ASSERT_EQ(icp_server_register(s, "Echo", echo, nullptr), ICP_OK);
    Tls tls("server");
    ASSERT_EQ(icp_server_set_tls(s, tls.get()), ICP_OK);
    if (icp_server_start(s, 2) == ICP_OK) {
      server_ = s;
    } else {
      icp_server_destroy(s);   // the port is not free yet
      std::this_thread::sleep_for(100ms);
    }
  }
  ASSERT_NE(server_, nullptr);
  EXPECT_EQ(call_text(client, "two"), "two");   // the client reconnects with its certificate
}

namespace {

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

TEST_F(TlsTest, RefusalsAreLogged) {
  icp_set_logger(collect, ICP_LOG_INFO, nullptr);
  start(Tls("server").with_peers("pc-a"));
  EXPECT_EQ(connect(Tls("rogue/pc-x")), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "TLS handshake failed"));
  EXPECT_EQ(connect(Tls("pc-b")), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "certificate 'pc-b' is not allowed"));
  icp_set_logger(nullptr, ICP_LOG_INFO, nullptr);
}

// Phase 5, task 3: what runs out is named before it stops communication (report 19.6).
TEST_F(TlsTest, ExpiringCertificatesWarn) {
  icp_set_logger(collect, ICP_LOG_WARN, nullptr);
  start(Tls("soon"));   // the server's own certificate: 10 days left
  EXPECT_TRUE(logged(ICP_LOG_WARN, "soon.pem' expires in 9 days")) << "own certificate";
  // Each side warns about the other's certificate as an audit line.
  ASSERT_EQ(connect(Tls("pc-a")), ICP_OK) << error_;
  EXPECT_TRUE(logged(ICP_LOG_WARN, "audit: expiring peer=tls://127.0.0.1:"));
  EXPECT_TRUE(logged(ICP_LOG_WARN, "caller=soon reason=\"certificate expires in 9 days"));
  icp_server_destroy(server_);
  server_ = nullptr;
  start(Tls("server"));
  ASSERT_EQ(connect(Tls("soon")), ICP_OK) << error_;
  {
    std::lock_guard lock(g_log_mutex);
    int peers = 0;
    for (const auto& [l, m] : g_log) peers += m.find("audit: expiring") != std::string::npos;
    EXPECT_GE(peers, 1);
  }
  icp_set_logger(nullptr, 0, nullptr);
}

TEST_F(TlsTest, StaleRevocationListWarnsAndRefuses) {
  icp_set_logger(collect, ICP_LOG_WARN, nullptr);
  Tls tls("server");
  tls.crl = pki("stale-crl.pem");
  start(tls);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "stale-crl.pem' expired on"));
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH) << error_;
  EXPECT_TRUE(logged(ICP_LOG_WARN, "(CRL has expired)"));   // the server names why
  icp_set_logger(nullptr, 0, nullptr);
}

TEST_F(TlsTest, RevocationListIsReloaded) {
  // A running server takes a replaced crl.pem for the next connections: no restart.
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("icp-crl-" + std::to_string(::testing::UnitTest::GetInstance()->random_seed()) +
                                                    "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(dir);
  const fs::path crl = dir / "crl.pem";
  fs::copy_file(pki("stale-crl.pem"), crl);
  icp_set_logger(collect, ICP_LOG_INFO, nullptr);
  Tls tls("server");
  tls.crl = crl.string();
  start(tls);
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH) << error_;   // the list has expired
  fs::copy_file(pki("crl.pem"), crl, fs::copy_options::overwrite_existing);
  fs::last_write_time(crl, fs::file_time_type::clock::now() + std::chrono::seconds(5));
  std::this_thread::sleep_for(1100ms);   // checked at most once a second
  EXPECT_EQ(connect(Tls("pc-a")), ICP_OK) << error_;
  EXPECT_TRUE(logged(ICP_LOG_INFO, "crl.pem' reloaded"));
  EXPECT_EQ(connect(Tls("pc-lost")), ICP_ERR_AUTH) << error_;   // the new list is checked too
  // A broken file is logged; the list loaded before stays in use.
  { std::ofstream(crl, std::ios::trunc) << "not a list"; }
  fs::last_write_time(crl, fs::file_time_type::clock::now() + std::chrono::seconds(10));
  std::this_thread::sleep_for(1100ms);
  EXPECT_EQ(connect(Tls("pc-a")), ICP_OK) << error_;
  EXPECT_TRUE(logged(ICP_LOG_WARN, "stays in use"));
  EXPECT_EQ(connect(Tls("pc-lost")), ICP_ERR_AUTH) << error_;
  icp_set_logger(nullptr, 0, nullptr);
  icp_server_destroy(server_);
  server_ = nullptr;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
}

TEST_F(TlsTest, RefusalsNameTheProblem) {
  icp_set_logger(collect, ICP_LOG_WARN, nullptr);
  start(Tls("server").with_crl());
  EXPECT_EQ(connect(Tls("pc-lost")), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "(certificate revoked)"));
  EXPECT_EQ(connect(Tls("expired")), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "(certificate has expired)"));
  // A client trusting our CA but presenting another CA's certificate: the server says why.
  EXPECT_EQ(connect(Tls("rogue/pc-x")), ICP_ERR_AUTH);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "(unable to get local issuer certificate)"));
  icp_server_destroy(server_);
  server_ = nullptr;
  // A client names why it refused the server's certificate.
  start(Tls("expired"));
  EXPECT_EQ(connect(Tls("pc-a")), ICP_ERR_AUTH);
  EXPECT_NE(error_.find("certificate has expired"), std::string::npos) << error_;
  icp_set_logger(nullptr, 0, nullptr);
}

TEST(TlsLog, PlainTcpOnTheNetworkWarns) {
  {
    std::lock_guard lock(g_log_mutex);
    g_log.clear();
  }
  icp_set_logger(collect, ICP_LOG_WARN, nullptr);
  icp_server* local = nullptr;
  ASSERT_EQ(icp_server_create("tcp://127.0.0.1:0", nullptr, &local), ICP_OK);
  ASSERT_EQ(icp_server_start(local, 1), ICP_OK);
  icp_server* network = nullptr;
  ASSERT_EQ(icp_server_create("tcp://0.0.0.0:0", nullptr, &network), ICP_OK);
  ASSERT_EQ(icp_server_start(network, 1), ICP_OK);
  EXPECT_TRUE(logged(ICP_LOG_WARN, "without encryption"));
  {
    std::lock_guard lock(g_log_mutex);
    int warnings = 0;
    for (const auto& [l, m] : g_log) warnings += m.find("without encryption") != std::string::npos;
    EXPECT_EQ(warnings, 1);   // only the server on the network
  }
  icp_set_logger(nullptr, 0, nullptr);
  icp_server_destroy(network);
  icp_server_destroy(local);
}

TEST_F(TlsTest, OneLineCalls) {
  start(Tls("server"));
  const std::string text = "one line";
  auto call = [&](int* status) {
    std::string out;
    *status = icp_call(endpoint_.c_str(), "Echo", reinterpret_cast<const uint8_t*>(text.data()), text.size(), 5000,
                       [](int st, const uint8_t* data, size_t len, void* user) {
                         if (st == ICP_OK) static_cast<std::string*>(user)->assign(reinterpret_cast<const char*>(data), len);
                       },
                       &out);
    return out;
  };
  int status = ICP_OK;
  call(&status);
  EXPECT_EQ(status, ICP_ERR_INVALID_ARG);   // no certificate for the process yet
  Tls tls("pc-a");
  ASSERT_EQ(icp_set_tls(tls.get()), ICP_OK) << icp_last_error();
  EXPECT_EQ(call(&status), text);
  EXPECT_EQ(status, ICP_OK) << icp_last_error();
  Tls bad("nobody");
  EXPECT_EQ(icp_set_tls(bad.get()), ICP_ERR_INVALID_ARG);
  EXPECT_EQ(icp_set_tls(nullptr), ICP_OK);
}

TEST_F(TlsTest, DefaultServerOnTls) {
  // icp_listen on tls:// takes the process's certificate, and its allowlist.
  EXPECT_EQ(icp_listen("tls://127.0.0.1:0", 1), ICP_ERR_INVALID_ARG);
  Tls tls = Tls("server").with_peers("pc-a");
  ASSERT_EQ(icp_set_tls(tls.get()), ICP_OK);
  ASSERT_EQ(icp_serve("Echo", echo, nullptr), ICP_OK);
  ASSERT_EQ(icp_listen("tls://127.0.0.1:0", 1), ICP_OK) << icp_last_error();
  endpoint_ = icp_listen_endpoint();
  icp_client* client = nullptr;
  ASSERT_EQ(connect(Tls("pc-a"), &client), ICP_OK) << error_;
  EXPECT_EQ(call_text(client, "default"), "default");
  EXPECT_EQ(connect(Tls("pc-b")), ICP_ERR_AUTH);
}
