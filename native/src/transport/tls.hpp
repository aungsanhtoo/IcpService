// tls.hpp - TLS for tls:// endpoints (Phase 5, report Section 19.2).
//
// TLS 1.3 only, mutual: both sides present a certificate signed by the configured CA and
// check the other's (signature, validity period, and the revocation list if one is given).
// Names on top of that:
//   - a server admits only clients whose certificate carries one of its allowed names
//     (none configured: any certificate of the CA);
//   - a client accepts only a server whose certificate carries one of its expected names
//     (none configured: the host of the endpoint, a DNS name or an IP address).
// A certificate's names are its DNS (and IP) subject alternative names, or its common name
// when it has no DNS names. Its identity, shown to handlers, is the first of them.
#pragma once

#include <asio/ssl/context.hpp>

#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

typedef struct x509_st X509;

namespace icp::transport {

struct TlsConfig {
  std::string ca_file;        // PEM: the CA certificate(s) that sign peers
  std::string cert_file;      // PEM: this side's certificate, then any intermediates
  std::string key_file;       // PEM: its private key
  std::string key_password;   // "" when the key is not encrypted
  std::string crl_file;       // PEM: revocation list(s) of the CA; "" for none
  std::vector<std::string> peers;   // allowed (server) or expected (client) peer names
};

// Splits "a;b; c" into names, trimming spaces and dropping empty entries.
std::vector<std::string> split_names(const std::string& text);

class TlsContext {
 public:
  enum class Role { Server, Client };

  // Reads the files now. Throws TransportError(ICP_ERR_INVALID_ARG) naming the file and the
  // problem: missing, unreadable, not PEM, key not matching the certificate, ...
  static std::shared_ptr<TlsContext> create(const TlsConfig& config, Role role);

  asio::ssl::context& context() { return context_; }
  const std::vector<std::string>& peers() const { return peers_; }
  Role role() const { return role_; }

  // Takes a replaced revocation list (Phase 5, task 3): when the file's time has changed, its
  // lists are added to the context, so a running server or pool uses a new crl.pem for the
  // connections that follow without a restart. Checks the file at most once a second; call it
  // before each handshake. A file that cannot be read is logged and the lists already loaded
  // stay in use. Thread-safe.
  void refresh_crl();

 private:
  TlsContext(asio::ssl::context::method method, Role role) : context_(method), role_(role) {}

  asio::ssl::context context_;
  Role role_;
  std::vector<std::string> peers_;
  std::string crl_file_;   // "" without a revocation list
  std::mutex crl_mutex_;
  std::filesystem::file_time_type crl_time_{};     // of the file loaded last
  std::filesystem::file_time_type crl_failed_{};   // of a file that could not be loaded (logged once)
  std::chrono::steady_clock::time_point crl_checked_{};
};

// The identity of a certificate: its first DNS name, else its first IP address, else its
// common name; "" for none.
std::string certificate_identity(X509* cert);

// True when the certificate carries one of 'names' (DNS names, with the certificate's
// wildcards; IP addresses; or the common name of a certificate without DNS names).
bool certificate_matches(X509* cert, const std::vector<std::string>& names);

// Why this side did not accept the peer's certificate ("certificate has expired",
// "certificate revoked", "CRL has expired", ...), or "" when it did (or the handshake failed
// for another reason, such as the peer refusing this side's certificate).
std::string verify_problem(SSL* ssl);

// Certificates and revocation lists that run out stop all communication (report 19.6), so
// the library warns ahead: an audit line "expiring" for a peer certificate that expires
// within kExpiryWarningDays (TlsContext::create warns about its own certificate and
// revocation list the same way).
inline constexpr int kExpiryWarningDays = 30;
inline constexpr int kCrlWarningDays = 7;
void warn_if_expiring(X509* cert, const std::string& peer, const std::string& identity);

}  // namespace icp::transport
