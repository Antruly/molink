#include "tls_identity.h"

#if MOLINK_HAVE_OPENSSL

#include <openssl/bio.h>
#include <openssl/ec.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <system_error>

#include "platform/private_file.h"

namespace molink {
namespace {

namespace fs = std::filesystem;

std::string format_fingerprint(const unsigned char* digest, unsigned int len) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 3);
  for (unsigned int i = 0; i < len; ++i) {
    if (i != 0) out.push_back(':');
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}

bool fingerprint_of(X509* cert, std::string& out) {
  if (cert == nullptr) return false;
  unsigned char digest[EVP_MAX_MD_SIZE] = {};
  unsigned int length = 0;
  if (X509_digest(cert, EVP_sha256(), digest, &length) != 1) return false;
  out = format_fingerprint(digest, length);
  return true;
}

bool write_certificate_pem(const std::string& path, X509* cert) {
  BIO* bio = BIO_new_file(path.c_str(), "wb");
  if (bio == nullptr) return false;
  const bool ok = PEM_write_bio_X509(bio, cert) == 1;
  BIO_free(bio);
  return ok;
}

/// Serialises @p key as an unencrypted PEM in memory.
///
/// The key is deliberately not written through `BIO_new_file`: that creates the
/// file with the process umask (typically 0644) and only a later chmod makes it
/// owner-only, so there is a window in which any local account can read the
/// private key. The bytes go through platform::write_private_file instead,
/// which makes its temporary owner-only before renaming it into place.
bool key_pem(EVP_PKEY* key, std::string& out) {
  BIO* bio = BIO_new(BIO_s_mem());
  if (bio == nullptr) return false;
  const bool ok =
      PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr) == 1;
  char* data = nullptr;
  const long length = ok ? BIO_get_mem_data(bio, &data) : 0;
  if (length > 0) out.assign(data, static_cast<std::size_t>(length));
  BIO_free(bio);
  return ok && !out.empty();
}

bool load_certificate(const std::string& path, X509** cert) {
  BIO* bio = BIO_new_file(path.c_str(), "rb");
  if (bio == nullptr) return false;
  *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  return *cert != nullptr;
}

bool load_key(const std::string& path, EVP_PKEY** key) {
  BIO* bio = BIO_new_file(path.c_str(), "rb");
  if (bio == nullptr) return false;
  *key = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  return *key != nullptr;
}

bool generate_identity(const std::string& cert_path, const std::string& key_path,
                       const std::string& common_name, long validity_days,
                       const std::vector<std::string>& subject_alt_names,
                       std::string& fingerprint, std::string& error) {
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr);
  if (ctx == nullptr) {
    error = "could not create the key context";
    return false;
  }
  EVP_PKEY* key = nullptr;
  bool ok = EVP_PKEY_keygen_init(ctx) == 1 &&
            EVP_PKEY_CTX_set_ec_paramgen_curve_nid(
                ctx, NID_X9_62_prime256v1) == 1 &&
            EVP_PKEY_keygen(ctx, &key) == 1;
  EVP_PKEY_CTX_free(ctx);
  if (!ok || key == nullptr) {
    error = "could not generate the device key";
    if (key != nullptr) EVP_PKEY_free(key);
    return false;
  }

  X509* cert = X509_new();
  if (cert == nullptr) {
    EVP_PKEY_free(key);
    error = "could not allocate the certificate";
    return false;
  }
  std::random_device random;
  const long serial =
      static_cast<long>((random() & 0x7fffffffu) ^ (random() << 1));
  ok = X509_set_version(cert, 2) == 1;
  if (ok) ASN1_INTEGER_set(X509_get_serialNumber(cert), serial);
  if (ok) {
    ok = X509_gmtime_adj(X509_getm_notBefore(cert), -60) != nullptr;
  }
  if (ok) {
    ok = X509_gmtime_adj(X509_getm_notAfter(cert),
                         60ll * 60 * 24 * validity_days) != nullptr;
  }
  if (ok) ok = X509_set_pubkey(cert, key) == 1;
  // OpenSSL 3 returns a const pointer; the setters still take a mutable one.
  X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(cert));
  const std::string cn = common_name.empty() ? "moLink" : common_name;
  if (ok && name != nullptr) {
    ok = X509_NAME_add_entry_by_txt(
             name, "CN", MBSTRING_ASC,
             reinterpret_cast<const unsigned char*>(cn.c_str()), -1, -1, 0) ==
         1;
    if (ok) ok = X509_set_issuer_name(cert, name) == 1;
  } else {
    ok = false;
  }
  // Extensions. A browser pinning `serverCertificateHashes` still checks that
  // the certificate is valid for the origin host, so the name list has to
  // include every address the page may use (loopback and the LAN addresses).
  // Without it the QUIC handshake is rejected before any WebTransport request.
  if (ok) {
    X509V3_CTX v3;
    X509V3_set_ctx_nodb(&v3);
    X509V3_set_ctx(&v3, cert, cert, nullptr, nullptr, 0);
    const auto add = [&](int nid, const std::string& value) {
      X509_EXTENSION* ext =
          X509V3_EXT_conf_nid(nullptr, &v3, nid, value.c_str());
      if (ext == nullptr) return false;
      const bool added = X509_add_ext(cert, ext, -1) == 1;
      X509_EXTENSION_free(ext);
      return added;
    };
    ok = add(NID_basic_constraints, "critical,CA:FALSE") &&
         add(NID_key_usage, "critical,digitalSignature") &&
         add(NID_ext_key_usage, "serverAuth");
    if (ok && !subject_alt_names.empty()) {
      std::string san = "DNS:localhost";
      for (const std::string& address : subject_alt_names) {
        if (address.empty()) continue;
        san += ",IP:" + address;
      }
      ok = add(NID_subject_alt_name, san);
    }
  }
  if (ok) ok = X509_sign(cert, key, EVP_sha256()) > 0;
  if (!ok) {
    error = "could not build the self-signed certificate";
    X509_free(cert);
    EVP_PKEY_free(key);
    return false;
  }

  std::string print;
  std::string key_text;
  std::string key_error;
  ok = fingerprint_of(cert, print) && write_certificate_pem(cert_path, cert) &&
       key_pem(key, key_text) &&
       platform::write_private_file(key_path, key_text, key_error);
  if (!ok) {
    error = "could not write the device certificate";
    if (!key_error.empty()) error += ": " + key_error;
  }
  if (ok) fingerprint = std::move(print);
  X509_free(cert);
  EVP_PKEY_free(key);
  return ok;
}

}  // namespace

tls_identity load_or_create_tls_identity(const std::string& config_dir,
                                         const std::string& common_name) {
  tls_identity identity;
  if (config_dir.empty()) {
    identity.error = "cannot resolve the configuration directory";
    return identity;
  }
  const fs::path dir = fs::path(config_dir) / "tls";
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    identity.error = "cannot create the TLS directory";
    return identity;
  }
  identity.cert_path = (dir / "device.crt").string();
  identity.key_path = (dir / "device.key").string();

  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
  if (load_certificate(identity.cert_path, &cert) &&
      load_key(identity.key_path, &key) &&
      X509_check_private_key(cert, key) == 1 &&
      fingerprint_of(cert, identity.fingerprint)) {
    X509_free(cert);
    EVP_PKEY_free(key);
    return identity;
  }
  if (cert != nullptr) X509_free(cert);
  if (key != nullptr) EVP_PKEY_free(key);
  // A half-written or mismatched pair would otherwise pin a certificate that
  // can never complete a handshake; regenerate instead.
  fs::remove(identity.cert_path, ec);
  fs::remove(identity.key_path, ec);
  if (!generate_identity(identity.cert_path, identity.key_path, common_name,
                         /*validity_days=*/3650, /*subject_alt_names=*/{},
                         identity.fingerprint, identity.error)) {
    return identity;
  }
  return identity;
}

/// True when the certificate at @p path expires within @p seconds (or cannot
/// be read at all).
bool certificate_expires_within(const std::string& path, long seconds) {
  X509* cert = nullptr;
  if (!load_certificate(path, &cert)) return true;
  const ASN1_TIME* not_after = X509_get0_notAfter(cert);
  bool expiring = true;
  if (not_after != nullptr) {
    ASN1_TIME* deadline = ASN1_TIME_new();
    if (deadline != nullptr) {
      const time_t when = time(nullptr) + seconds;
      if (ASN1_TIME_set(deadline, when) != nullptr) {
        expiring = ASN1_TIME_compare(not_after, deadline) <= 0;
      }
      ASN1_TIME_free(deadline);
    }
  }
  X509_free(cert);
  return expiring;
}

/// The name list a certificate was generated for, remembered next to it.
///
/// The certificate itself cannot be edited, and comparing its ASN.1 name list
/// would mean parsing addresses back out of GENERAL_NAMES. A sidecar file says
/// exactly which addresses went in, so a host whose LAN address changed (or a
/// certificate generated before names were added at all) is regenerated
/// instead of being reused with a name browsers reject.
std::string alt_name_fingerprint(const std::vector<std::string>& names) {
  std::string joined;
  for (const std::string& name : names) {
    if (name.empty()) continue;
    joined += name;
    joined.push_back('\n');
  }
  return joined;
}

std::string read_alt_name_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::string();
  std::string out((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  return out;
}

tls_identity load_or_create_webtransport_identity(
    const std::string& config_dir, const std::string& common_name,
    const std::vector<std::string>& subject_alt_names) {
  tls_identity identity;
  if (config_dir.empty()) {
    identity.error = "cannot resolve the configuration directory";
    return identity;
  }
  const fs::path dir = fs::path(config_dir) / "tls";
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    identity.error = "cannot create the TLS directory";
    return identity;
  }
  identity.cert_path = (dir / "webtransport.crt").string();
  identity.key_path = (dir / "webtransport.key").string();
  const std::string names_path = (dir / "webtransport.san").string();
  const std::string wanted_names = alt_name_fingerprint(subject_alt_names);

  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
  const bool usable =
      !certificate_expires_within(identity.cert_path, 2 * 24 * 3600) &&
      read_alt_name_file(names_path) == wanted_names &&
      load_certificate(identity.cert_path, &cert) &&
      load_key(identity.key_path, &key) &&
      X509_check_private_key(cert, key) == 1 &&
      fingerprint_of(cert, identity.fingerprint);
  if (cert != nullptr) X509_free(cert);
  if (key != nullptr) EVP_PKEY_free(key);
  if (usable) return identity;

  // Rotate two days before a browser would start refusing it, or when the
  // addresses this host answers on have changed.
  fs::remove(identity.cert_path, ec);
  fs::remove(identity.key_path, ec);
  if (!generate_identity(identity.cert_path, identity.key_path, common_name,
                         /*validity_days=*/13, subject_alt_names,
                         identity.fingerprint, identity.error)) {
    return identity;
  }
  std::ofstream names_out(names_path, std::ios::binary | std::ios::trunc);
  if (names_out) names_out << wanted_names;
  return identity;
}

}  // namespace molink

#else  // !MOLINK_HAVE_OPENSSL

namespace molink {

tls_identity load_or_create_tls_identity(const std::string&, const std::string&) {
  tls_identity identity;
  identity.error = "this build has no OpenSSL; encrypted transport is unavailable";
  return identity;
}

tls_identity load_or_create_webtransport_identity(
    const std::string&, const std::string&,
    const std::vector<std::string>&) {
  tls_identity identity;
  identity.error = "this build has no OpenSSL; WebTransport is unavailable";
  return identity;
}

}  // namespace molink

#endif
