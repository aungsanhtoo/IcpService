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

#include <memory>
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

 private:
  TlsContext(asio::ssl::context::method method, Role role) : context_(method), role_(role) {}

  asio::ssl::context context_;
  Role role_;
  std::vector<std::string> peers_;
};

// The identity of a certificate: its first DNS name, else its first IP address, else its
// common name; "" for none.
std::string certificate_identity(X509* cert);

// True when the certificate carries one of 'names' (DNS names, with the certificate's
// wildcards; IP addresses; or the common name of a certificate without DNS names).
bool certificate_matches(X509* cert, const std::vector<std::string>& names);

}  // namespace icp::transport
