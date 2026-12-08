#pragma once

#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "platform/paths.h"

namespace molink::platform {

/// Where the system keeps its PEM trust bundle.
///
/// The update client hands this path to the TLS context. Two problems made it
/// platform code: the release kit's OpenSSL build on Windows reads the Windows
/// certificate store itself and has no portable PEM path, and every Linux
/// family tucks the bundle somewhere slightly different. Keeping the list here
/// keeps that knowledge out of the HTTP/update path.
///
/// The environment override comes first because a packaged build or a test may
/// point at its own bundle; a variable that names a missing file is ignored
/// instead of breaking every HTTPS request.
inline std::string ca_bundle_from_environment(const env_lookup& env) {
  for (const char* name : {"SSL_CERT_FILE", "CURL_CA_BUNDLE"}) {
    const std::string value = env(name);
    if (value.empty()) continue;
    std::error_code ec;
    if (std::filesystem::is_regular_file(value, ec)) return value;
  }
  return std::string();
}

/// Candidate bundle paths tried, in order, when no environment override names
/// an existing file. Empty on Windows: there is no guaranteed PEM path and the
/// linked OpenSSL reads the certificate store directly.
inline std::vector<std::string> default_ca_bundle_paths() {
#if defined(_WIN32)
  return {};
#else
  return {
      "/etc/ssl/certs/ca-certificates.crt",  // Debian, Ubuntu, Arch, Alpine
      "/etc/pki/tls/certs/ca-bundle.crt",    // Fedora, RHEL, openSUSE
      "/etc/ssl/ca-bundle.pem",              // openSUSE
      "/etc/pki/tls/cacert.pem",             // OpenELEC
      "/etc/ssl/cert.pem",                   // macOS, Alpine, FreeBSD
  };
#endif
}

/// Resolved trust bundle path, or an empty string when the platform has none
/// (Windows) or every candidate is missing. Callers treat empty as "let the
/// TLS library use its own defaults".
inline std::string system_ca_bundle(const env_lookup& env) {
  const std::string override_path = ca_bundle_from_environment(env);
  if (!override_path.empty()) return override_path;
  for (const std::string& path : default_ca_bundle_paths()) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec)) return path;
  }
  return std::string();
}

inline std::string system_ca_bundle() { return system_ca_bundle(process_env()); }

}  // namespace molink::platform
