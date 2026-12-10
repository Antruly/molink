#pragma once

#include <string>

#include <uv.h>

#include "platform/error_text.h"

namespace molink::net {

/// Human-readable text for a libuv status code.
///
/// uv_strerror() cannot be used here: the Windows release kit ships a
/// libuvcpp archive that statically links libuv without exporting it, so the
/// symbol is an unresolved external at link time (LNK2019 on windows-core).
/// The transport failures that matter on this path are a small fixed set;
/// everything else falls back to strerror() on Unix and to the numeric code.
inline std::string transport_reason(int code) {
  switch (code) {
    case UV_EPROTO: return "protocol error";
    case UV_ETIMEDOUT: return "connection timed out";
    case UV_ECONNREFUSED: return "connection refused";
    case UV_ECONNRESET: return "connection reset by peer";
    case UV_ECONNABORTED: return "connection aborted";
    case UV_EPIPE: return "broken pipe";
    case UV_ENOTCONN: return "socket is not connected";
    case UV_EHOSTUNREACH: return "host unreachable";
    case UV_ENETUNREACH: return "network unreachable";
    case UV_ENETDOWN: return "network is down";
    case UV_EHOSTDOWN: return "host is down";
    case UV_ENOENT: return "host not found";
    case UV_EACCES: return "permission denied";
    case UV_EOF: return "connection closed";
    case UV_ECANCELED: return "operation canceled";
    default: break;
  }
  const std::string text = platform::system_error_text(code);
  if (!text.empty()) return text;
  return "error code " + std::to_string(code);
}

/// Whether the status says the peer was never reached, as opposed to a
/// handshake or protocol problem. TLS runs *after* the TCP connect, so a
/// failure in this set means no TLS happened at all: reporting the TLS state
/// (libuvcpp says "no TLS session" when the session was never created) sends
/// the reader looking for a certificate problem that does not exist.
inline bool unreachable_status(int code) {
  switch (code) {
    case UV_ECONNREFUSED:
    case UV_ETIMEDOUT:
    case UV_ENETUNREACH:
    case UV_EHOSTUNREACH:
    case UV_ENETDOWN:
    case UV_EHOSTDOWN:
      return true;
    default:
      return false;
  }
}

/// Explain a failed *request* (the connect succeeded, or a pooled keep-alive
/// connection was reused) with the libuv status the client reported.
///
/// The registration/poll paths used to log only `server request failed (-104)`,
/// which names neither the cause nor whether a retry could help. The numeric
/// status is still carried in parentheses so support can match it against the
/// client log, and the readable reason comes first.
inline std::string describe_request_failure(int status) {
  if (status == 0) return "server request failed";
  return "server request failed: " + transport_reason(status) + " (" +
         std::to_string(status) + ")";
}

/// Whether a failed request failed on a *pooled* connection that the peer had
/// already torn down (a directory restart, an idle keep-alive reaper). Such a
/// failure says nothing about the request itself: the socket was dead before
/// the request bytes left, so retrying an idempotent request on a fresh
/// connection is safe and turns a restart into a sub-second blip instead of a
/// full retry interval.
inline bool stale_connection_status(int status) {
  switch (status) {
    case UV_ECONNRESET:
    case UV_EPIPE:
    case UV_ECANCELED:
    case UV_EOF:
    case UV_ENOTCONN:
      return true;
    default:
      return false;
  }
}

/// Explain a failed connect to a directory-style HTTP(S) endpoint.
///
/// The three failures an operator has to tell apart are "nothing answers on
/// that address", "the peer is not speaking TLS" and "the certificate did not
/// verify"; a single "no TLS session" for all of them costs a support round
/// trip every time. `status` is the libuv status of the connect attempt and
/// `peer_verify` the peer-verification text libuvcpp kept (empty when the
/// build has no OpenSSL or the check never ran).
inline std::string describe_connect_failure(int status,
                                            const std::string& peer_verify,
                                            bool tls) {
  static const std::string kNoSession = "no TLS session";
  const std::string prefix = "could not connect to the server";
  if (unreachable_status(status)) {
    return prefix + ": " + transport_reason(status);
  }
  // A real verification failure (expired certificate, unknown issuer, name
  // mismatch) only counts when a session existed: "no TLS session" means the
  // handshake never started, which is a different problem and is handled
  // below.
  if (!peer_verify.empty() && peer_verify != "ok" &&
      peer_verify != kNoSession) {
    return prefix + ": the certificate check failed: " + peer_verify;
  }
  if (tls) {
    if (peer_verify == kNoSession || status == 0) {
      return prefix +
             ": the TLS handshake did not complete (check that the URL is "
             "https:// and the port really serves TLS)";
    }
    // The TCP connection is up and TLS failed: name the transport reason so a
    // peer that hangs up mid-handshake is not mistaken for a certificate
    // problem (libuvcpp leaves the verification text empty in that case).
    return prefix + ": the TLS handshake failed: " + transport_reason(status);
  }
  if (status != 0) {
    return prefix + ": " + transport_reason(status);
  }
  return prefix;
}

}  // namespace molink::net
