#pragma once

#include <string>
#include <vector>

namespace molink {

/// Per-device TLS identity for the encrypted transports.
///
/// The certificate is self-signed on purpose: clients pin its SHA-256
/// fingerprint through the already authenticated signaling/code exchange
/// instead of trusting a public CA. It is generated once and reused, so the
/// pin survives restarts.
struct tls_identity {
  std::string cert_path;
  std::string key_path;
  /// Lowercase hex SHA-256 of the DER certificate, colon separated.
  std::string fingerprint;
  /// Empty when the identity is usable.
  std::string error;

  bool ok() const { return error.empty() && !cert_path.empty(); }
};

/// Load `tls/device.crt` + `tls/device.key` from @p config_dir, generating a
/// self-signed certificate on first use. Never throws.
tls_identity load_or_create_tls_identity(const std::string& config_dir,
                                         const std::string& common_name);

/// Short-lived identity for WebTransport.
///
/// A browser only accepts `serverCertificateHashes` for a self-signed ECDSA
/// P-256 certificate whose validity is at most 14 days, so this identity is
/// rotated rather than pinned: it is regenerated when fewer than two days are
/// left. Clients learn its fingerprint from `welcome` each session.
///
/// @p subject_alt_names are the addresses the certificate must be valid for
/// (`127.0.0.1`, `::1`, and this host's dialable addresses). Browsers still
/// check the name on a pinned certificate, so a certificate with no
/// subjectAltName is refused with "Opening handshake failed".
tls_identity load_or_create_webtransport_identity(
    const std::string& config_dir, const std::string& common_name,
    const std::vector<std::string>& subject_alt_names);

}  // namespace molink
