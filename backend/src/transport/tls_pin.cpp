#include "transport/tls_pin.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "platform/private_file.h"

#ifndef MOLINK_HAVE_OPENSSL
#define MOLINK_HAVE_OPENSSL 0
#endif

#if MOLINK_HAVE_OPENSSL
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#endif

namespace molink {
namespace {

namespace fs = std::filesystem;

#if MOLINK_HAVE_OPENSSL
std::string digest_of(X509* cert) {
  unsigned char digest[EVP_MAX_MD_SIZE] = {};
  unsigned int length = 0;
  if (X509_digest(cert, EVP_sha256(), digest, &length) != 1) {
    return std::string();
  }
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(length * 3);
  for (unsigned int i = 0; i < length; ++i) {
    if (i != 0) out.push_back(':');
    out.push_back(kHex[digest[i] >> 4]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}
#endif

/// The cache directory. Every process that pins a certificate lands here, so
/// it is forced owner-only before the first PEM is written: the temp parent is
/// world-writable and the default umask would leave the directory listable and
/// (on a shared group) writable by other local accounts.
fs::path pin_directory() {
  std::error_code ignored;
  const fs::path dir = fs::temp_directory_path(ignored) / "molink-pins";
  fs::create_directories(dir, ignored);
  platform::restrict_directory_to_owner(dir.string());
  return dir;
}

/// Store @p content under @p path through the shared private-file writer.
///
/// The pinned certificate is handed to the TLS stack as a CA file while this
/// code may still be refreshing it, so the write has to be atomic: the shared
/// writer fills `<path>.tmp` owner-only and renames it over the target in one
/// step, and a reader therefore sees either the old PEM or the new one, never
/// a half-written file. A plain truncating open would also follow a symlink
/// planted at the predictable cache name and write through it.
bool store_private(const fs::path& path, const std::string& content,
                   std::string& err) {
  return platform::write_private_file(path.string(), content, err);
}

}  // namespace

std::string normalize_fingerprint(const std::string& fingerprint) {
  std::string out;
  out.reserve(fingerprint.size());
  for (unsigned char c : fingerprint) {
    if (c == ':' || c == '-' || c == ' ' || c == '\t') continue;
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

pinned_certificate pin_certificate(const std::string& pem,
                                   const std::string& expected_fingerprint) {
  pinned_certificate result;
  if (pem.empty()) {
    result.error = "no certificate was provided";
    return result;
  }
  std::string fingerprint;
#if MOLINK_HAVE_OPENSSL
  BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
  if (bio == nullptr) {
    result.error = "could not read the certificate";
    return result;
  }
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (cert == nullptr) {
    result.error = "the advertised certificate is not valid PEM";
    return result;
  }
  fingerprint = digest_of(cert);
  X509_free(cert);
  if (fingerprint.empty()) {
    result.error = "could not hash the certificate";
    return result;
  }
#else
  if (!expected_fingerprint.empty()) {
    result.error = "this build cannot verify certificate fingerprints";
    return result;
  }
  // Stable content-addressed name without a crypto library.
  std::size_t hash = 1469598103934665603ull;
  for (unsigned char c : pem) {
    hash ^= c;
    hash *= 1099511628211ull;
  }
  fingerprint = std::to_string(hash);
#endif

  if (!expected_fingerprint.empty() &&
      normalize_fingerprint(expected_fingerprint) !=
          normalize_fingerprint(fingerprint)) {
    result.error = "the advertised certificate does not match its fingerprint";
    return result;
  }
  result.fingerprint = fingerprint;

  std::string name = normalize_fingerprint(fingerprint);
  if (name.empty()) name = "cert";
  const fs::path path = pin_directory() / (name + ".pem");
  std::error_code ignored;
  if (!fs::exists(path, ignored)) {
    std::string write_error;
    if (!store_private(path, pem, write_error)) {
      result.error = "could not cache the certificate: " + write_error;
      return result;
    }
  } else {
    // Reuse the cached copy only if it is the same certificate.
    std::ifstream in(path, std::ios::binary);
    std::string existing((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
    std::string write_error;
    if (existing != pem && !store_private(path, pem, write_error)) {
      result.error = "could not refresh the certificate cache: " + write_error;
      return result;
    }
  }
  result.ca_path = path.string();
  return result;
}

}  // namespace molink
