// The short-lived WebTransport identity: a browser rejects a pinned
// certificate that is not valid for the origin, so the generated certificate
// must carry the loopback and LAN addresses, and it must be regenerated when
// that list changes (a DHCP address move would otherwise leave a certificate
// naming an address the host no longer has).
#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include <unistd.h>

#include "tls_identity.h"

namespace {

namespace fs = std::filesystem;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

/// The text form of every extension, which is enough to look for the names
/// and usages a browser checks without rebuilding the ASN.1 walk here.
std::string extensions_of(const std::string& path) {
  BIO* bio = BIO_new_file(path.c_str(), "rb");
  if (bio == nullptr) return std::string();
  X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
  BIO_free(bio);
  if (cert == nullptr) return std::string();
  std::string text;
  for (int i = 0; i < X509_get_ext_count(cert); ++i) {
    const X509_EXTENSION* ext = X509_get_ext(cert, i);
    BIO* out = BIO_new(BIO_s_mem());
    if (out != nullptr &&
        X509V3_EXT_print(out, const_cast<X509_EXTENSION*>(ext), 0, 0) == 1) {
      char* data = nullptr;
      const long length = BIO_get_mem_data(out, &data);
      if (length > 0) text.append(data, static_cast<std::size_t>(length));
      text.push_back('\n');
    }
    BIO_free(out);
  }
  X509_free(cert);
  return text;
}

bool contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

}  // namespace

int main() {
  const fs::path dir =
      fs::temp_directory_path() /
      ("molink-wt-identity-" + std::to_string(static_cast<long>(::getpid())));
  std::error_code ec;
  fs::remove_all(dir, ec);

  const std::vector<std::string> names = {"127.0.0.1", "::1",
                                          "192.168.2.112"};
  molink::tls_identity first =
      molink::load_or_create_webtransport_identity(dir.string(),
                                                   "test-device-webtransport",
                                                   names);
  expect(first.ok(), "the identity is generated");
  expect(first.fingerprint.size() == 95,
         "the fingerprint is 32 colon-separated SHA-256 bytes");

  const std::string text = extensions_of(first.cert_path);
  expect(contains(text, "CA:FALSE"), "the certificate is not a CA");
  expect(contains(text, "TLS Web Server Authentication"),
         "the certificate carries the serverAuth usage");
  expect(contains(text, "DNS:localhost"), "localhost is named");
  expect(contains(text, "IP Address:127.0.0.1"), "loopback is named");
  expect(contains(text, "IP Address:192.168.2.112"),
         "the LAN address is named");
  expect(!contains(text, "IP Address:10.0.0.9"),
         "an address that was not requested is absent");

  // Validity must stay under the browser's two-week limit.
  {
    BIO* bio = BIO_new_file(first.cert_path.c_str(), "rb");
    X509* cert = bio != nullptr
                     ? PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)
                     : nullptr;
    BIO_free(bio);
    int days = 0;
    int seconds = 0;
    const bool measured =
        cert != nullptr &&
        ASN1_TIME_diff(&days, &seconds, X509_get0_notBefore(cert),
                       X509_get0_notAfter(cert)) == 1;
    expect(measured, "the validity window is readable");
    expect(measured && days <= 14 && days >= 12,
           "the certificate lives inside the two-week browser limit");
    X509_free(cert);
  }

  // The same list reuses the certificate: the pinned fingerprint a page just
  // learned must not change on the next restart.
  molink::tls_identity again = molink::load_or_create_webtransport_identity(
      dir.string(), "test-device-webtransport", names);
  expect(again.ok(), "the identity loads");
  expect(again.fingerprint == first.fingerprint,
         "the same name list reuses the certificate");

  // A moved address regenerates it, because the old certificate no longer
  // covers the host the page dials.
  std::vector<std::string> moved = names;
  moved.push_back("10.0.0.9");
  molink::tls_identity rotated = molink::load_or_create_webtransport_identity(
      dir.string(), "test-device-webtransport", moved);
  expect(rotated.ok(), "the identity regenerates");
  expect(rotated.fingerprint != first.fingerprint,
         "a new address rotates the certificate");
  expect(contains(extensions_of(rotated.cert_path), "IP Address:10.0.0.9"),
         "the new address is named in the regenerated certificate");

  fs::remove_all(dir, ec);
  std::printf("tls_identity: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
