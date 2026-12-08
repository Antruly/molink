// The pinned-certificate cache: content addressing, reuse, refresh, and the
// rule that every write goes through the shared private-file path.
//
// The cache lands in a predictable name under the temp directory, so a plain
// truncating open would follow a symlink planted there and write the PEM
// through it. The writer used here fills `<name>.tmp` and renames it into
// place, which replaces a planted link instead of writing through it, and
// leaves a reader either the old PEM or the new one.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "transport/tls_pin.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

namespace fs = std::filesystem;
using molink::normalize_fingerprint;
using molink::pin_certificate;
using molink::pinned_certificate;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq(const std::string& actual, const std::string& wanted,
               const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\", wanted \"%s\")\n", description,
               actual.c_str(), wanted.c_str());
}

// Self-signed CN=molink-tls-pin-test, sha256
// 32:13:e0:9c:f6:c8:67:c6:44:dc:8e:d3:69:63:ea:6c:21:2f:85:75:2a:45:c7:c0:98:55:38:49:5a:61:9d:56
const char kPem[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIC/DCCAeSgAwIBAgIUaKYFV9GMdOdCvQ6rDLrJXhavkoAwDQYJKoZIhvcNAQEL\n"
    "BQAwHjEcMBoGA1UEAwwTbW9saW5rLXRscy1waW4tdGVzdDAeFw0yNjEyMDgwNzE3\n"
    "MDRaFw0zNjEyMDUwNzE3MDRaMB4xHDAaBgNVBAMME21vbGluay10bHMtcGluLXRl\n"
    "c3QwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEKAoIBAQDI7F9b3bJgIBXnomZq\n"
    "6xNnPTYY7qb4I0wy0bJy49jU+k9R7eNsTRDHQPakGROW+naA48c0H8Sc7osc4Um/\n"
    "GoW5A/0F70CBTj95IwUimj2r8A5s1/zIp1sCXwOLyBGxgX5mcig3u9Cp+zNYd4tr\n"
    "27CSBaVQKMpxd45ogtQjunQWB1PUdHnbAX3FyZYXxxiR4iyjXBKu2U6OE1LnzYiw\n"
    "7/NXcbDhX5UkLW/lmiusf6VXb1zb4ci4XMTdd4pW8ZZtBiHyc+OeykOWEl0kzAWZ\n"
    "jrFYesbX5o7YWKrhQZv9NgpkFct4A6wP/gMet/aq33TovjBmyzQhOxR4gKZRJ7oG\n"
    "RKCDAgMBAAGjMjAwMB0GA1UdDgQWBBSnLtjifsRX7Z/MSVS3cPi9EZ42LzAPBgNV\n"
    "HRMBAf8EBTADAQH/MA0GCSqGSIb3DQEBCwUAA4IBAQBb9hrTcYPaFlpr7ILfejp2\n"
    "6QBQrybmyKqKN4h7nUqZ0sU8lAd6CBhvV2LEXgEzqIWSP5h/tvNUsSnP6RMyrSba\n"
    "hFUXAOw9k8S7ImOH3XtQnOMHdDCi/cYHa+nEJt6b+d4y5WYb7lfpe8i4Q4tboBQf\n"
    "jO59tvNydydrs+opA28I9nfw8Sw6Ifvblj7lscywUfia9eokPGvTcGrSHhj9S/nC\n"
    "2dJ3+wQFFK0TYU9NMOQe5UCv8SrUpMxEbDcKoIqveJMvjPnOFrMPjXBYUis9UAXx\n"
    "KDcxVrgJAs93V3aDi4H+4c1GmWh8ozEg+4rHO+lBV8cx+8AHVe07L4C94f5LIB75\n"
    "-----END CERTIFICATE-----\n";

const char kFingerprint[] =
    "32:13:e0:9c:f6:c8:67:c6:44:dc:8e:d3:69:63:ea:6c:21:2f:85:75:2a:45:c7:"
    "c0:98:55:38:49:5a:61:9d:56";

std::string read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

void write_file(const fs::path& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

fs::path cache_path() {
  std::error_code ignored;
  return fs::temp_directory_path(ignored) / "molink-pins" /
         (normalize_fingerprint(kFingerprint) + ".pem");
}

void test_fingerprint_normalization() {
  expect_eq(normalize_fingerprint("AA:bb-CC dd\tEE"), "aabbccddee",
            "fingerprints compare without separators or case");
  expect_eq(normalize_fingerprint(""), "", "an empty fingerprint stays empty");
}

void test_cache_is_written_private_and_complete() {
  const fs::path target = cache_path();
  std::error_code ignored;
  fs::remove(target, ignored);
  fs::remove(fs::path(target.string() + ".tmp"), ignored);

  const pinned_certificate pin = pin_certificate(kPem, kFingerprint);
  expect(pin.error.empty(), "a matching fingerprint is accepted");
  expect_eq(pin.fingerprint, std::string(kFingerprint),
            "the cached name is the certificate's own sha256");
  expect_eq(pin.ca_path, target.string(), "the cache path is content addressed");
  expect_eq(read_file(target), std::string(kPem),
            "the cache holds the advertised PEM byte for byte");
  expect(!fs::exists(fs::path(target.string() + ".tmp")),
         "a completed write leaves no temporary behind");
#if !defined(_WIN32)
  struct stat info {};
  const bool have_stat = ::stat(target.c_str(), &info) == 0;
  expect(have_stat, "the cached certificate can be stat'ed");
  expect(have_stat && (info.st_mode & 0777) == 0600,
         "the cached certificate is owner-only");

  struct stat dir_info {};
  const bool have_dir = ::stat(target.parent_path().c_str(), &dir_info) == 0;
  expect(have_dir, "the cache directory can be stat'ed");
  expect(have_dir && (dir_info.st_mode & 0777) == 0700,
         "the cache directory is owner-only");
#endif
}

void test_reuse_and_refresh() {
  const fs::path target = cache_path();
  const pinned_certificate again = pin_certificate(kPem, kFingerprint);
  expect(again.error.empty(), "an unchanged certificate is reused");
  expect_eq(again.ca_path, target.string(), "reuse keeps the same cache path");

  // A damaged cache (a crash mid-write, a user edit) must be replaced by the
  // PEM the directory server advertised, not left in place.
  write_file(target, "-----BEGIN CERTIFICATE-----\ntrncated");
  const pinned_certificate repaired = pin_certificate(kPem, kFingerprint);
  expect(repaired.error.empty(), "a damaged cache entry is refreshed");
  expect_eq(read_file(target), std::string(kPem),
            "the refresh restores the full PEM");
}

void test_mismatch_is_rejected() {
  const char kOther[] =
      "00:11:22:33:44:55:66:77:88:99:aa:bb:cc:dd:ee:ff:00:11:22:33:44:55:66:"
      "77:88:99:aa:bb:cc:dd:ee:ff";
  const pinned_certificate bad = pin_certificate(kPem, kOther);
  expect(!bad.error.empty(), "a wrong fingerprint is rejected");
  expect(bad.error.find("does not match") != std::string::npos,
         "the rejection names the mismatch");
  const pinned_certificate empty = pin_certificate("", kFingerprint);
  expect(!empty.error.empty(), "an empty PEM is rejected");
}

#if !defined(_WIN32)
void test_planted_symlink_is_replaced() {
  const fs::path target = cache_path();
  const fs::path sentinel = fs::path(target.string() + ".sentinel");
  std::error_code ignored;
  fs::remove(target, ignored);
  write_file(sentinel, "sentinel");
  fs::create_symlink(sentinel, target, ignored);
  if (!fs::is_symlink(target)) {
    // A filesystem without symlinks cannot hit this case; the other checks
    // still cover the writer.
    std::fprintf(stderr, "note: symlink unavailable, skipping link check\n");
    return;
  }
  const pinned_certificate pin = pin_certificate(kPem, kFingerprint);
  expect(pin.error.empty(), "a pinned cache path under a link still resolves");
  expect_eq(read_file(sentinel), "sentinel",
            "the PEM is not written through a planted link");
  expect(!fs::is_symlink(target), "the planted link is replaced by a real file");
  expect_eq(read_file(target), std::string(kPem),
            "the replacement holds the PEM");
  fs::remove(sentinel, ignored);
}
#endif

}  // namespace

int main() {
  test_fingerprint_normalization();
  test_cache_is_written_private_and_complete();
  test_reuse_and_refresh();
  test_mismatch_is_rejected();
#if !defined(_WIN32)
  test_planted_symlink_is_replaced();
#endif
  std::printf("tls_pin_cache: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
