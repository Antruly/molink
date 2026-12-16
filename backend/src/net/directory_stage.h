#pragma once

// Pure helpers for the directory transport's staged diagnostics.
//
// The registration and signalling paths used to surface a failed directory
// connection as a single opaque number (`server request failed (-104)`), so
// DNS, TCP, TLS and the request itself could not be told apart from the log.
// Everything that turns an observation into a log line, classifies a failure
// or decides which resolved address to try next lives here as pure functions:
// the transport includes it, and the unit test asserts the exact fields
// without touching a socket.

#include <cstddef>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <string>
#include <vector>

#include <uv.h>

#include "dial_settings.h"

namespace molink::net {

/// Why a dial attempt failed, at the stage that failed.
enum class dial_failure {
  none,
  timeout,
  certificate,
  reset,
  refused,
  unreachable,
  handshake,
  unknown,
};

inline const char* dial_failure_name(dial_failure failure) {
  switch (failure) {
    case dial_failure::none: return "none";
    case dial_failure::timeout: return "timeout";
    case dial_failure::certificate: return "certificate";
    case dial_failure::reset: return "reset";
    case dial_failure::refused: return "refused";
    case dial_failure::unreachable: return "unreachable";
    case dial_failure::handshake: return "handshake";
    case dial_failure::unknown: return "unknown";
  }
  return "unknown";
}

/// Classify a TLS-stage failure from libuv's status, OpenSSL's last
/// `SSL_ERROR_*` (0 when unknown) and libuvcpp's peer-verification text.
///
/// A certificate problem wins over the transport status: libuvcpp reports a
/// verification failure as `UV_EPROTO` too, but the verify text names it. An
/// empty or "no TLS session" verify text must not be mistaken for a
/// certificate failure - it means the handshake never got that far.
inline dial_failure classify_tls_failure(int status, int ssl_error,
                                         const std::string& verify) {
  static const std::string kNoSession = "no TLS session";
  if (!verify.empty() && verify != "ok" && verify != kNoSession) {
    return dial_failure::certificate;
  }
  if (status == UV_ETIMEDOUT) return dial_failure::timeout;
  if (status == UV_ECONNRESET || status == UV_EPIPE ||
      status == UV_ECONNABORTED) {
    return dial_failure::reset;
  }
  if (status == UV_ECONNREFUSED) return dial_failure::refused;
  if (status == UV_ENETUNREACH || status == UV_EHOSTUNREACH ||
      status == UV_ENETDOWN || status == UV_EHOSTDOWN) {
    return dial_failure::unreachable;
  }
  // A peer that hangs up mid-handshake shows up as EOF (or a bare protocol
  // error) with no verification text: the session existed, it just never
  // completed.
  if (status == UV_EPROTO || status == UV_EOF) return dial_failure::handshake;
  if (ssl_error != 0) return dial_failure::handshake;
  return dial_failure::unknown;
}

/// Classify a failure that happened before TCP was up. Uses the same names so
/// `kind=` means the same thing on both stages.
inline dial_failure classify_tcp_failure(int status) {
  if (status == UV_ETIMEDOUT) return dial_failure::timeout;
  if (status == UV_ECONNRESET || status == UV_EPIPE ||
      status == UV_ECONNABORTED) {
    return dial_failure::reset;
  }
  if (status == UV_ECONNREFUSED) return dial_failure::refused;
  if (status == UV_ENETUNREACH || status == UV_EHOSTUNREACH ||
      status == UV_ENETDOWN || status == UV_EHOSTDOWN) {
    return dial_failure::unreachable;
  }
  return dial_failure::unknown;
}

/// Everything one stage line may need. Callers fill what applies.
struct dial_line {
  std::string host;     ///< the directory's name, as in the URL
  std::string address;  ///< the numeric address actually dialled
  std::string sni;      ///< host name handed to TLS
  std::string alpn;     ///< negotiated protocol (tls_ok only)
  std::string verify;   ///< peer-verification text (tls_error only)
  std::string reason;   ///< readable transport reason
  int status = 0;
  int ssl_error = 0;
  long long ms = 0;
  int attempt = 1;
  int attempts = 1;
  bool fallback_next = false;  ///< another address will be tried
};

inline std::string dial_attempt_suffix(const dial_line& line) {
  std::string out = " attempt=" + std::to_string(line.attempt) + "/" +
                    std::to_string(line.attempts);
  if (line.fallback_next) out += " fallback=next";
  return out;
}

/// ` sni=<name>` when TLS really carries the name. An IP-literal target has no
/// legal SNI name, so the field is omitted rather than printed empty.
inline std::string sni_suffix(const dial_line& line) {
  return line.sni.empty() ? std::string() : " sni=" + line.sni;
}

/// `stage=tcp dns=<ip> tcp_begin[ sni=<host>]`
inline std::string tcp_begin_line(const dial_line& line) {
  return "stage=tcp dns=" + line.address + " tcp_begin" + sni_suffix(line) +
         dial_attempt_suffix(line);
}

/// `stage=tcp dns=<ip> tcp=ok <ms>[ sni=<host>] tls_begin`
inline std::string tcp_ok_line(const dial_line& line) {
  return "stage=tcp dns=" + line.address + " tcp=ok " +
         std::to_string(line.ms) + "ms" + sni_suffix(line) + " tls_begin" +
         dial_attempt_suffix(line);
}

/// `stage=tcp dns=<ip> tcp_error=<code> <ms> (<reason>) kind=<...>`
inline std::string tcp_error_line(const dial_line& line,
                                  dial_failure failure) {
  return "stage=tcp dns=" + line.address + " tcp_error=" +
         std::to_string(line.status) + " " + std::to_string(line.ms) +
         "ms kind=" + dial_failure_name(failure) + " (" + line.reason + ")" +
         dial_attempt_suffix(line);
}

/// `stage=tls dns=<ip> tls_ok <ms>[ alpn=<...>][ sni=<host>]`
inline std::string tls_ok_line(const dial_line& line) {
  std::string out = "stage=tls dns=" + line.address + " tls_ok " +
                    std::to_string(line.ms) + "ms";
  if (!line.alpn.empty()) out += " alpn=" + line.alpn;
  out += sni_suffix(line) + dial_attempt_suffix(line);
  return out;
}

/// `stage=tls dns=<ip> tls_error=<code> <ms> kind=<...> (<reason>)[ ssl=..][
/// verify=..]`. The numeric status is always present so a line can be grepped
/// by code; `kind=` names the stage's diagnosis.
inline std::string tls_error_line(const dial_line& line,
                                  dial_failure failure) {
  std::string code = std::to_string(line.status);
  if (line.ssl_error != 0) {
    code += "/ssl=" + std::to_string(line.ssl_error);
  }
  std::string out = "stage=tls dns=" + line.address + " tls_error=" + code +
                    " " + std::to_string(line.ms) + "ms kind=" +
                    dial_failure_name(failure) + " (" + line.reason + ")";
  if (!line.verify.empty()) out += " verify=" + line.verify;
  out += sni_suffix(line) + dial_attempt_suffix(line);
  return out;
}

inline std::atomic<int>& dial_family();

/// Resolution order, preserved inside each family: the first address is the
/// one the resolver ranked highest. Empty entries and duplicates are dropped.
/// When IPv6 is disabled at runtime, every IPv6 literal is removed before the
/// family preference is applied; the caller notices an emptied list and says
/// "no usable address family (IPv6 disabled)" instead of failing silently.
inline std::vector<std::string> dial_order(
    const std::vector<std::string>& resolved, bool ipv6_first) {
  std::vector<std::string> out;
  for (const std::string& raw : resolved) {
    std::string address = raw;
    if (address.size() >= 2 && address.front() == '[' &&
        address.back() == ']') {
      address = address.substr(1, address.size() - 2);
    }
    if (address.empty()) continue;
    const bool is_v6 = address.find(':') != std::string::npos;
    if (is_v6 && !dial_ipv6_allowed()) continue;
    bool seen = false;
    for (const std::string& kept : out) {
      if (kept == address) {
        seen = true;
        break;
      }
    }
    if (!seen) out.push_back(std::move(address));
  }
  // Keep the resolver's ranking inside each family, just move the preferred
  // family to the front: same addresses, different first attempt. An explicit
  // ipv4/ipv6 preference from the runtime settings wins over the caller's
  // hint; `auto` keeps the hint (which the dial loop derives from family
  // memory and the probe counter).
  bool prefer_v6 = ipv6_first;
  if (!dial_ipv6_allowed()) {
    prefer_v6 = false;
  } else {
    const dial_family_preference preference = dial_preference();
    if (preference == dial_family_preference::ipv4) prefer_v6 = false;
    if (preference == dial_family_preference::ipv6) prefer_v6 = true;
  }
  std::stable_partition(out.begin(), out.end(),
                        [prefer_v6](const std::string& a) {
                          return (a.find(':') != std::string::npos) == prefer_v6;
                        });
  return out;
}

/// Order for the current runtime policy. `ipv4` puts IPv4 first, `ipv6` puts
/// IPv6 first, and `auto` follows the remembered working family (IPv6 until
/// IPv4 has proven to work). The periodic re-probe counter is left alone here;
/// `dial_tries_ipv6_first()` owns that decision for the dial loop.
inline std::vector<std::string> dial_order(
    const std::vector<std::string>& resolved) {
  bool prefer_v6 = true;
  if (!dial_ipv6_allowed()) {
    prefer_v6 = false;
  } else if (dial_preference() == dial_family_preference::ipv4) {
    prefer_v6 = false;
  } else if (dial_preference() == dial_family_preference::automatic &&
             dial_family().load() == 4) {
    prefer_v6 = false;
  }
  return dial_order(resolved, prefer_v6);
}

/// Which family the directory currently lives on. `0` = no opinion (keep the
/// resolver's order), `6` = the last successful dial was IPv6, `4` = it was
/// IPv4. The value only decides who gets the first attempt.
inline std::atomic<int>& dial_family() {
  static std::atomic<int> family{0};
  return family;
}

/// Dials since the family was last confirmed. Every `probe_every()`-th dial
/// re-tries IPv6 first even while IPv4 is carrying the traffic, so a network
/// that regains IPv6 is picked up again instead of being written off forever.
inline std::atomic<unsigned>& dial_counter() {
  static std::atomic<unsigned> counter{0};
  return counter;
}

/// How often the IPv6 path is re-probed while IPv4 is in use (0 disables the
/// re-probe: honour that by never preferring IPv6 again). Read per call so a
/// test can change the environment without restarting the process.
inline unsigned dial_probe_every() {
  const char* raw = std::getenv("MOLINK_DIAL_IPV6_PROBE_EVERY");
  if (raw == nullptr || *raw == '\0') return 10u;
  const long parsed = std::strtol(raw, nullptr, 10);
  return parsed <= 0 ? 0u : static_cast<unsigned>(parsed);
}

/// Head start an IPv6 attempt gets when IPv4 is also available. A dial that
/// has not connected by then yields to IPv4 instead of burning the caller's
/// whole budget - a dead AAAA record must cost about a second, not five.
///
/// Only the `auto` policy uses the short head start. `ipv6` deliberately gives
/// IPv6 the dial's full timeout (no head start line at all), and `ipv4` never
/// starts on IPv6. `MOLINK_DIAL_IPV6_HEADSTART_MS` still tunes the `auto`
/// window for tests.
inline int dial_ipv6_headstart_ms() {
  if (!dial_ipv6_allowed()) return 0;
  if (dial_preference() != dial_family_preference::automatic) return 0;
  const char* raw = std::getenv("MOLINK_DIAL_IPV6_HEADSTART_MS");
  if (raw == nullptr || *raw == '\0') return 1000;
  const long parsed = std::strtol(raw, nullptr, 10);
  return parsed < 0 ? 0 : static_cast<int>(parsed);
}

/// True when this dial should give IPv6 the first attempt.
inline bool dial_tries_ipv6_first() {
  if (!dial_ipv6_allowed()) return false;
  switch (dial_preference()) {
    case dial_family_preference::ipv6:
      return true;
    case dial_family_preference::ipv4:
      // Never try IPv6 first and never re-probe it.
      return false;
    case dial_family_preference::automatic:
      break;
  }
  if (dial_family().load() != 4) return true;
  const unsigned every = dial_probe_every();
  if (every == 0) return false;
  return (dial_counter().fetch_add(1) + 1) % every == 0;
}

/// Record the family that actually carried a dial, so the next one starts
/// where the network demonstrably works.
inline void note_dial_family(bool ipv6) {
  dial_family().store(ipv6 ? 6 : 4);
}

/// True when `text` is a dotted-quad IPv4 literal. Purely textual (no socket):
/// the only caller is deciding whether another, IPv4-only resolution is worth
/// a round trip.
inline bool is_ipv4_literal(const std::string& text) {
  int part = 0;
  int digits = 0;
  int value = 0;
  for (std::size_t i = 0; i <= text.size(); ++i) {
    if (i == text.size() || text[i] == '.') {
      if (digits == 0 || digits > 3) return false;
      if (value > 255) return false;
      ++part;
      digits = 0;
      value = 0;
      if (i == text.size()) break;
      continue;
    }
    const char c = text[i];
    if (c < '0' || c > '9') return false;
    ++digits;
    value = value * 10 + (c - '0');
  }
  return part == 4;
}

inline bool has_ipv4_address(const std::vector<std::string>& addresses) {
  for (const std::string& address : addresses) {
    if (is_ipv4_literal(address)) return true;
  }
  return false;
}

/// A host usable as an SNI name. RFC 6066 forbids IP literals in SNI, and
/// libuvcpp skips them, so the stage line must not claim otherwise.
inline bool is_sni_name(const std::string& host) {
  return !host.empty() && !is_ipv4_literal(host) &&
         host.find(':') == std::string::npos;
}

/// True for the loopback literals and the one name that always means them.
inline bool is_loopback_text(const std::string& text) {
  if (text == "localhost") return true;
  if (text == "::1" || text == "[::1]") return true;
  return text.size() >= 4 && text.compare(0, 4, "127.") == 0;
}

/// The loopback address to retry once on, after every resolved address of a
/// dial failed below TLS. Empty means "do not retry".
///
/// A host that runs the directory itself cannot always reach the name it
/// registered with (issue #13): consumer routers rarely hairpin, so the public
/// name refuses or times out from inside the LAN while the same service is
/// listening on `0.0.0.0:28430` on this very machine. Once TCP has failed for
/// all resolved addresses, one attempt to loopback on the same port costs an
/// immediate refusal when the directory really is elsewhere, and turns
/// "the ID server never connects" into a working registration when it is here.
///
/// No retry when the URL already points at loopback, when a loopback address
/// was already dialled, or when the failure came from TLS or from the peer
/// (a certificate or reset answer proves something was listening at the
/// published address, so another address would be a different server).
inline std::string loopback_retry_address(dial_failure failure,
                                          const std::vector<std::string>& tried,
                                          const std::string& host) {
  switch (failure) {
    case dial_failure::refused:
    case dial_failure::unreachable:
    case dial_failure::timeout:
      break;
    default:
      return std::string();
  }
  if (is_loopback_text(host)) return std::string();
  for (const std::string& address : tried) {
    if (is_loopback_text(address)) return std::string();
  }
  // Same family as the last address tried, so an IPv6-only directory on this
  // machine is reached on ::1 rather than on an address it never bound.
  const bool ipv6 =
      !tried.empty() && tried.back().find(':') != std::string::npos;
  return ipv6 ? "::1" : "127.0.0.1";
}

/// The addresses of one dial, consumed in resolution order.
struct dial_plan {
  std::vector<std::string> addresses;
  std::size_t next = 0;
};

/// Next address to dial, or empty when the plan is exhausted.
inline std::string dial_next(dial_plan& plan) {
  while (plan.next < plan.addresses.size()) {
    std::string address = plan.addresses[plan.next++];
    if (!address.empty()) return address;
  }
  return std::string();
}

/// Delay before the next address is attempted after `failure`.
///
/// A refusal or an unreachable address is specific to that address: move on
/// at once. A timeout/reset/handshake failure may be a transient property of
/// the path, so give it a configurable pause before falling back.
inline int dial_retry_delay_ms(dial_failure failure, int backoff_ms) {
  if (backoff_ms <= 0) return 0;
  switch (failure) {
    case dial_failure::timeout:
    case dial_failure::reset:
    case dial_failure::handshake:
      return backoff_ms;
    default:
      return 0;
  }
}

/// Parse a millisecond setting from the environment. Non-numeric or empty
/// text keeps `fallback`; a parsed value is clamped into [minimum, maximum].
inline int parse_millis_setting(const char* text, int fallback, int minimum,
                                int maximum) {
  if (text == nullptr || *text == '\0') return fallback;
  char* end = nullptr;
  const long value = std::strtol(text, &end, 10);
  if (end == text || *end != '\0') return fallback;
  if (value < minimum) return minimum;
  if (value > maximum) return maximum;
  return static_cast<int>(value);
}

/// Budgets for one directory dial.
///
/// `handshake_timeout_ms` is the client-side bound on the TLS handshake and
/// defaults to 10 s to match the server's own handshake guard. The timer is
/// started when TCP comes up, which is before the ClientHello reaches the
/// server, so the client gives up first. `retry_backoff_ms` is the pause
/// before falling back to another address after a transient TLS failure.
struct dial_policy {
  int handshake_timeout_ms = 10000;
  int retry_backoff_ms = 250;
  /// Try the same port on loopback once after a below-TLS failure, so a
  /// directory running on this machine stays reachable when the router does
  /// not hairpin its own public name (issue #13). `MOLINK_DIRECTORY_LOOPBACK_RETRY=0`
  /// turns it off.
  bool loopback_retry = true;
};

/// `0`, `off`, `no` and `false` disable a flag; anything else (including an
/// empty value) leaves the default in place.
inline bool env_flag_disabled(const char* name) {
  const char* value = std::getenv(name);
  if (value == nullptr) return false;
  std::string text(value);
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return text == "0" || text == "off" || text == "no" || text == "false";
}

inline dial_policy dial_policy_from_env() {
  dial_policy policy;
  policy.handshake_timeout_ms = parse_millis_setting(
      std::getenv("MOLINK_DIRECTORY_TLS_TIMEOUT_MS"), 10000, 1000, 60000);
  policy.retry_backoff_ms = parse_millis_setting(
      std::getenv("MOLINK_DIRECTORY_DIAL_BACKOFF_MS"), 250, 0, 10000);
  policy.loopback_retry = !env_flag_disabled("MOLINK_DIRECTORY_LOOPBACK_RETRY");
  return policy;
}

/// Exponential delay between pending polls after consecutive failures.
/// One second after the first failure, doubling, capped (15 s by default).
/// A healthy poll resets the counter, so steady state is unaffected.
inline int pending_backoff_ms(int failures, int base_ms = 1000,
                              int cap_ms = 15000) {
  if (failures <= 0 || base_ms <= 0) return 0;
  if (cap_ms <= 0) cap_ms = base_ms;
  int delay = base_ms;
  for (int i = 1; i < failures && delay < cap_ms; ++i) {
    if (delay > cap_ms / 2) {
      delay = cap_ms;
      break;
    }
    delay *= 2;
  }
  return delay > cap_ms ? cap_ms : delay;
}

/// The stage a `server_client` error text came from. The directory transport
/// words its failures via `describe_connect_failure`, so the text is enough
/// to keep the stage visible even when the caller only gets a string back.
inline std::string pending_stage(const std::string& error) {
  if (error.find("certificate check failed") != std::string::npos) {
    return "tls_cert";
  }
  if (error.find("TLS handshake") != std::string::npos) return "tls";
  if (error.find("server request timed out") != std::string::npos) {
    return "send";
  }
  if (error.find("server request failed") != std::string::npos) {
    return "send";
  }
  if (error.find("resolve") != std::string::npos) return "dns";
  if (error.find("could not connect") != std::string::npos) return "tcp";
  return "other";
}

inline std::string pending_code(const std::string& error) {
  if (error.find("certificate check failed") != std::string::npos) {
    return "certificate";
  }
  if (error.find("TLS handshake") != std::string::npos) return "handshake";
  if (error.find("request timed out") != std::string::npos) return "timeout";
  if (error.find("(-104)") != std::string::npos ||
      error.find("connection reset") != std::string::npos) {
    return "reset";
  }
  if (error.find("connection refused") != std::string::npos) return "refused";
  if (error.find("unreachable") != std::string::npos) return "unreachable";
  if (error.find("timed out") != std::string::npos) return "timeout";
  return "unknown";
}

/// `stage=<stage> code=<code> <original error>` - the p2p poll prefixes this
/// with its own context, so a bare `-104` can no longer be the whole story.
inline std::string pending_failure_line(const std::string& error) {
  return "stage=" + pending_stage(error) + " code=" + pending_code(error) +
         " " + (error.empty() ? std::string("request failed") : error);
}

}  // namespace molink::net
