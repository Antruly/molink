#pragma once

#include <string>

namespace molink {

/// One request to the ID directory (or any HTTP(S) endpoint with the same
/// shape). The transport is deliberately a free function so the heartbeat
/// retry path can be exercised without a whole `server_client`.
struct directory_http_request {
  bool post = false;
  /// Base URL: `http://host[:port]` or `https://host[:port]`, optionally with
  /// a path prefix. A trailing `/` is ignored.
  std::string url;
  std::string path;
  std::string query;
  std::string payload;
  /// PEM file holding the CA used for a TLS peer; empty keeps the default
  /// OpenSSL store.
  std::string ca_path;
  /// Skip certificate verification for an https:// URL. Off by default, so a
  /// request that does not ask for it keeps the strict peer check. When on,
  /// `ca_path` is still loaded but the chain and host name are not checked.
  bool insecure_tls = false;
  /// Wall-clock budget for name resolution, connect and send (each stage has
  /// its own deadline, as the synchronous libuvcpp calls used to).
  int timeout_ms = 5000;
};

/// Whether a request asks for a verified peer certificate. Kept as a single
/// mapping so the TLS setup and the cache key cannot drift apart, and so the
/// unit test can assert it without performing a handshake.
bool directory_http_verify_peer(const directory_http_request& request);

/// One HTTP response, including the parts the registration diagnostics need.
///
/// `body` is the verbatim response for the caller to parse. `body_code` is the
/// log-safe reason to report: the JSON `code` (or `error`) field when the body
/// has one, otherwise the first 120 bytes of the sanitized body. Credentials
/// (`token`, `invite`, `device_id`, ...) are redacted before that fallback is
/// kept, so it is safe to put into a log line or the status endpoint.
struct directory_http_result {
  /// HTTP status; 0 when no response was received (transport failure).
  int status = 0;
  std::string body;
  /// Error code from the directory, or a sanitized/truncated body snippet.
  std::string body_code;
  /// `Retry-After` in seconds; 0 when the header is absent/unparseable.
  int retry_after = 0;
};

/// Execute one request. Returns false and fills `error` on failure; on a
/// received response (including a 4xx/5xx) it returns true and fills `result`.
bool directory_http_execute(const directory_http_request& request,
                            directory_http_result& result,
                            std::string& error);

/// Compatibility overload for callers that only need the status and body.
///
/// DNS is resolved here rather than inside libuvcpp (issue #163): libuv's
/// asynchronous getaddrinfo cannot be cancelled, so an http client destroyed
/// while a lookup is in flight cannot close its uv loop. The loop's epoll and
/// signal-pipe descriptors then leak, and a heartbeat retrying against an
/// unreachable directory eventually exhausts the descriptor table; the next
/// `uv_loop_init` fails halfway and the very next `uv_run` dereferences its
/// NULL `internal_fields`.
bool directory_http_execute(const directory_http_request& request,
                            std::string& body, int& http_status,
                            std::string& error);

}  // namespace molink
