// The trust-store and system-error lookups the update client depends on.
//
// Both used to sit behind #if blocks in update_http.cpp. The point of moving
// them to platform/ is that the same rules apply on every host, so the test
// drives the environment explicitly and checks the Windows/POSIX difference
// only where it is part of the contract (no PEM path, no strerror).
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "platform/error_text.h"
#include "platform/trust_store.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_contains(const std::string& text, const char* needle,
                     const char* description) {
  ++checks;
  if (text.find(needle) != std::string::npos) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\")\n", description, text.c_str());
}

using env_entries = std::vector<std::pair<std::string, std::string>>;

platform::env_lookup lookup_of(env_entries entries) {
  return [entries](const char* name) {
    for (const auto& entry : entries) {
      if (entry.first == name) return entry.second;
    }
    return std::string();
  };
}

/// A file that disappears when the test ends, standing in for a PEM bundle.
struct temporary_bundle {
  std::filesystem::path path;

  temporary_bundle() {
    std::error_code ec;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch();
    path = std::filesystem::temp_directory_path(ec) /
           ("molink-trust-" + std::to_string(stamp.count()) + ".pem");
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << "-----BEGIN CERTIFICATE-----\n";
  }

  ~temporary_bundle() {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  }
};

void test_environment_override() {
  temporary_bundle bundle;

  const std::string via_ssl = platform::system_ca_bundle(
      lookup_of({{"SSL_CERT_FILE", bundle.path.string()}}));
  expect(via_ssl == bundle.path.string(),
         "SSL_CERT_FILE naming an existing file is used as-is");

  const std::string via_curl = platform::system_ca_bundle(
      lookup_of({{"CURL_CA_BUNDLE", bundle.path.string()}}));
  expect(via_curl == bundle.path.string(),
         "CURL_CA_BUNDLE is the second accepted override");

  const std::string both = platform::system_ca_bundle(lookup_of(
      {{"SSL_CERT_FILE", bundle.path.string()},
       {"CURL_CA_BUNDLE", "/nonexistent/curl-bundle.pem"}}));
  expect(both == bundle.path.string(),
         "SSL_CERT_FILE wins when both overrides name a file");

  const std::string missing = platform::system_ca_bundle(
      lookup_of({{"SSL_CERT_FILE", "/nonexistent/ca.pem"}}));
  expect(missing != "/nonexistent/ca.pem",
         "an override naming a missing file is ignored");
}

void test_default_paths() {
  const std::vector<std::string> paths = platform::default_ca_bundle_paths();
#if defined(_WIN32)
  expect(paths.empty(),
         "Windows reports no PEM path because OpenSSL reads the cert store");
  expect(platform::system_ca_bundle(lookup_of({})).empty(),
         "Windows resolves to an empty bundle");
#else
  expect(!paths.empty(), "POSIX lists bundle candidates");
  bool all_absolute = true;
  for (const std::string& path : paths) {
    if (path.empty() || path.front() != '/') all_absolute = false;
  }
  expect(all_absolute, "every candidate is an absolute path");

  const std::string resolved = platform::system_ca_bundle(lookup_of({}));
  if (resolved.empty()) {
    bool none_exists = true;
    std::error_code ec;
    for (const std::string& path : paths) {
      if (std::filesystem::is_regular_file(path, ec)) none_exists = false;
    }
    expect(none_exists,
           "an empty result means no candidate exists on this host");
  } else {
    std::error_code ec;
    expect(std::filesystem::is_regular_file(resolved, ec),
           "a resolved bundle is a regular file");
  }
#endif
}

void test_system_error_text() {
  const std::string negative = platform::system_error_text(-ENOENT);
  const std::string positive = platform::system_error_text(ENOENT);
#if defined(_WIN32)
  expect(negative.empty(), "Windows has no strerror text");
  expect(positive.empty(), "Windows has no strerror text for positive codes");
#else
  expect(!negative.empty(), "a negative errno maps to text");
  expect(negative == positive,
         "the sign of the errno does not change the text");
  expect_contains(negative, "No such file",
                  "ENOENT names the missing file");
#endif
}

}  // namespace

int main() {
  test_environment_override();
  test_default_paths();
  test_system_error_text();
  std::printf("platform_trust_store: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
