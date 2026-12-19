// tls.cpp - see tls.hpp.

#include "tls.hpp"

#include "transport/errors.hpp"
#include "transport/log.hpp"

#include <asio/ip/address.hpp>

#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <climits>
#include <cstdio>
#include <ctime>
#include <fstream>

namespace icp::transport {

namespace {

[[noreturn]] void bad_file(const std::string& what, const std::string& path, const std::string& problem) {
  throw TransportError(ICP_ERR_INVALID_ARG, "TLS " + what + " '" + path + "': " + problem);
}

// The text of OpenSSL's oldest queued error (and clears the queue), or 'fallback'.
std::string openssl_error(const std::string& fallback) {
  const unsigned long code = ERR_get_error();
  ERR_clear_error();
  if (code == 0) return fallback;
  char text[256];
  ERR_error_string_n(code, text, sizeof text);
  return text;
}

void require_readable(const std::string& what, const std::string& path) {
  if (path.empty()) throw TransportError(ICP_ERR_INVALID_ARG, "TLS " + what + " file is required");
  std::ifstream file(path, std::ios::binary);
  if (!file) bad_file(what, path, "cannot open the file");
}

// Whole days from now until 't' (negative once passed), and 't' as YYYY-MM-DD.
int days_until(const ASN1_TIME* t, std::string& date) {
  int days = 0;
  int seconds = 0;
  if (!t || !ASN1_TIME_diff(&days, &seconds, nullptr, t)) return INT_MAX;
  struct tm when {};
  if (ASN1_TIME_to_tm(t, &when) == 1) {
    char text[16];
    std::snprintf(text, sizeof text, "%04d-%02d-%02d", when.tm_year + 1900, when.tm_mon + 1, when.tm_mday);
    date = text;
  }
  return days - (seconds < 0 && days <= 0 ? 1 : 0);
}

// Warns when this side's certificate expires soon (or has expired: peers refuse it).
void warn_own_certificate(SSL_CTX* ctx, const std::string& path) {
  std::string date;
  const int days = days_until(X509_get0_notAfter(SSL_CTX_get0_certificate(ctx)), date);
  if (days >= kExpiryWarningDays) return;
  log(ICP_LOG_WARN, days < 0 ? "TLS certificate '" + path + "' expired on " + date +
                                   ": peers refuse it; renew it (icpcert.py renew)"
                             : "TLS certificate '" + path + "' expires in " + std::to_string(days) +
                                   " days (" + date + "): renew it (icpcert.py renew)");
}

// Adds every CRL in a PEM file to the context's store and turns on revocation checks.
void load_crls(SSL_CTX* ctx, const std::string& path) {
  require_readable("revocation list", path);
  BIO* bio = BIO_new_file(path.c_str(), "r");
  if (!bio) bad_file("revocation list", path, openssl_error("cannot open the file"));
  X509_STORE* store = SSL_CTX_get_cert_store(ctx);
  int count = 0;
  int soonest = INT_MAX;
  std::string soonest_date;
  while (X509_CRL* crl = PEM_read_bio_X509_CRL(bio, nullptr, nullptr, nullptr)) {
    std::string date;
    if (const int days = days_until(X509_CRL_get0_nextUpdate(crl), date); days < soonest) {
      soonest = days;
      soonest_date = date;
    }
    const int ok = X509_STORE_add_crl(store, crl);
    X509_CRL_free(crl);
    if (!ok) {
      BIO_free(bio);
      bad_file("revocation list", path, openssl_error("cannot add the list"));
    }
    ++count;
  }
  BIO_free(bio);
  ERR_clear_error();   // the loop ends with a "no start line" error
  if (count == 0) bad_file("revocation list", path, "no X509 CRL in PEM format found");
  X509_STORE_set_flags(store, X509_V_FLAG_CRL_CHECK);
  // An expired list makes every peer fail its check ("CRL has expired").
  if (soonest < 0)
    log(ICP_LOG_WARN, "TLS revocation list '" + path + "' expired on " + soonest_date +
                          ": every peer is refused until a new list is set (icpcert.py crl)");
  else if (soonest < kCrlWarningDays)
    log(ICP_LOG_WARN, "TLS revocation list '" + path + "' expires in " + std::to_string(soonest) + " days (" +
                          soonest_date + "): set a new one before (icpcert.py crl)");
}

std::filesystem::path utf8_path(const std::string& text) {
  return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

bool is_ip(const std::string& name) {
  std::error_code ec;
  (void)asio::ip::make_address(name, ec);
  return !ec;
}

}  // namespace

std::vector<std::string> split_names(const std::string& text) {
  std::vector<std::string> names;
  std::size_t start = 0;
  while (start <= text.size()) {
    const std::size_t end = std::min(text.find(';', start), text.size());
    std::string name = text.substr(start, end - start);
    const auto first = name.find_first_not_of(" \t");
    const auto last = name.find_last_not_of(" \t");
    if (first != std::string::npos) names.push_back(name.substr(first, last - first + 1));
    start = end + 1;
  }
  return names;
}

std::shared_ptr<TlsContext> TlsContext::create(const TlsConfig& config, Role role) {
  require_readable("CA certificate", config.ca_file);
  require_readable("certificate", config.cert_file);
  require_readable("private key", config.key_file);

  auto tls = std::shared_ptr<TlsContext>(new TlsContext(
      role == Role::Server ? asio::ssl::context::tls_server : asio::ssl::context::tls_client, role));
  tls->peers_ = config.peers;
  SSL_CTX* ctx = tls->context_.native_handle();
  ERR_clear_error();

  // TLS 1.3 only: no fallback to older versions (report 19.2).
  if (!SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) || !SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION))
    throw TransportError(ICP_ERR_INTERNAL, "TLS: cannot select TLS 1.3: " + openssl_error("unknown error"));
  SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_COMPRESSION);

  if (SSL_CTX_load_verify_locations(ctx, config.ca_file.c_str(), nullptr) != 1)
    bad_file("CA certificate", config.ca_file, openssl_error("not a PEM certificate"));
  if (role == Role::Server) {
    // The CA's name in the certificate request tells clients which certificate to send.
    if (STACK_OF(X509_NAME)* names = SSL_load_client_CA_file(config.ca_file.c_str()))
      SSL_CTX_set_client_CA_list(ctx, names);
  }

  const std::string password = config.key_password;
  tls->context_.set_password_callback(
      [password](std::size_t, asio::ssl::context::password_purpose) { return password; });
  if (SSL_CTX_use_certificate_chain_file(ctx, config.cert_file.c_str()) != 1)
    bad_file("certificate", config.cert_file, openssl_error("not a PEM certificate"));
  if (SSL_CTX_use_PrivateKey_file(ctx, config.key_file.c_str(), SSL_FILETYPE_PEM) != 1) {
    if (ERR_GET_REASON(ERR_peek_error()) == X509_R_KEY_VALUES_MISMATCH) {
      ERR_clear_error();
      bad_file("private key", config.key_file, "does not belong to the certificate '" + config.cert_file + "'");
    }
    bad_file("private key", config.key_file, openssl_error("not a PEM private key, or a wrong password"));
  }
  if (SSL_CTX_check_private_key(ctx) != 1)
    bad_file("private key", config.key_file, "does not belong to the certificate '" + config.cert_file + "'");

  warn_own_certificate(ctx, config.cert_file);
  if (!config.crl_file.empty()) {
    std::error_code ec;
    tls->crl_time_ = std::filesystem::last_write_time(utf8_path(config.crl_file), ec);
    load_crls(ctx, config.crl_file);
    tls->crl_file_ = config.crl_file;
    tls->crl_checked_ = std::chrono::steady_clock::now();
  }

  // Mutual: the server requires a client certificate, both sides verify the other's chain.
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  ERR_clear_error();
  return tls;
}

void TlsContext::refresh_crl() {
  if (crl_file_.empty()) return;
  std::lock_guard lock(crl_mutex_);
  const auto now = std::chrono::steady_clock::now();
  if (now - crl_checked_ < std::chrono::seconds(1)) return;
  crl_checked_ = now;
  std::error_code ec;
  const auto time = std::filesystem::last_write_time(utf8_path(crl_file_), ec);
  if (ec || time == crl_time_ || time == crl_failed_) return;
  try {
    // Added beside the lists loaded before; verification uses the newest valid one.
    load_crls(context_.native_handle(), crl_file_);
    crl_time_ = time;
    log(ICP_LOG_INFO, "TLS revocation list '" + crl_file_ + "' reloaded");
  } catch (const std::exception& e) {   // half copied, say: tried again once the file changes
    crl_failed_ = time;
    log(ICP_LOG_WARN, std::string(e.what()) + "; the revocation list loaded before stays in use");
  }
}

std::string verify_problem(SSL* ssl) {
  const long result = SSL_get_verify_result(ssl);
  return result == X509_V_OK ? std::string() : X509_verify_cert_error_string(result);
}

void warn_if_expiring(X509* cert, const std::string& peer, const std::string& identity) {
  std::string date;
  const int days = days_until(X509_get0_notAfter(cert), date);
  if (days < kExpiryWarningDays)
    audit(ICP_LOG_WARN, "expiring", peer, identity, {},
          "certificate expires in " + std::to_string(days) + " days (" + date + ")");
}

std::string certificate_identity(X509* cert) {
  if (!cert) return {};
  std::string ip;
  if (auto* names = static_cast<GENERAL_NAMES*>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr))) {
    std::string dns;
    for (int i = 0; i < sk_GENERAL_NAME_num(names) && dns.empty(); ++i) {
      const GENERAL_NAME* name = sk_GENERAL_NAME_value(names, i);
      if (name->type == GEN_DNS) {
        const auto* data = ASN1_STRING_get0_data(name->d.dNSName);
        dns.assign(reinterpret_cast<const char*>(data), static_cast<std::size_t>(ASN1_STRING_length(name->d.dNSName)));
      } else if (name->type == GEN_IPADD && ip.empty()) {
        const auto* data = ASN1_STRING_get0_data(name->d.iPAddress);
        const int len = ASN1_STRING_length(name->d.iPAddress);
        if (len == 4) {
          asio::ip::address_v4::bytes_type b;
          std::copy(data, data + 4, b.begin());
          ip = asio::ip::address_v4(b).to_string();
        } else if (len == 16) {
          asio::ip::address_v6::bytes_type b;
          std::copy(data, data + 16, b.begin());
          ip = asio::ip::address_v6(b).to_string();
        }
      }
    }
    GENERAL_NAMES_free(names);
    if (!dns.empty()) return dns;
  }
  if (!ip.empty()) return ip;
  char cn[256] = {};
  const int len = X509_NAME_get_text_by_NID(X509_get_subject_name(cert), NID_commonName, cn, sizeof cn);
  return len > 0 ? std::string(cn, static_cast<std::size_t>(len)) : std::string();
}

bool certificate_matches(X509* cert, const std::vector<std::string>& names) {
  if (!cert) return false;
  for (const auto& name : names) {
    if (is_ip(name) ? X509_check_ip_asc(cert, name.c_str(), 0) == 1
                    : X509_check_host(cert, name.c_str(), name.size(), 0, nullptr) == 1)
      return true;
  }
  return false;
}

}  // namespace icp::transport
