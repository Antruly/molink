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
  /// Wall-clock budget for name resolution, connect and send (each stage has
  /// its own deadline, as the synchronous libuvcpp calls used to).
  int timeout_ms = 5000;
};

/// Execute one request. Returns false and fills `error` on failure; on success
/// `http_status` and `body` describe the response.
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
