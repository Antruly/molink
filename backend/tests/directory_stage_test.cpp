// The directory transport's staged diagnostics: every dial line names its
// stage, a failure always carries a code, and the fallback walks the resolver
// order.
//
// The three failures an operator must tell apart are a TLS handshake that
// times out, a certificate that does not verify and a connection reset
// mid-handshake. Each is classified here from the pure inputs libuvcpp
// reports (libuv status, OpenSSL `SSL_ERROR_*`, verification text) and the
// exact line fields are asserted - no socket, no real network.
//
// The second half drives the request path against a real closed port and a
// peer that hangs up mid-handshake and reads the stage lines back through
// MOLINK_TRANSPORT_LOG, which the transport writes to stderr.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <uv.h>

#include "net/directory_stage.h"
#include "net/directory_http.h"

#if !defined(_WIN32)

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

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

void expect_missing(const std::string& text, const char* needle,
                    const char* description) {
  ++checks;
  if (text.find(needle) == std::string::npos) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\")\n", description, text.c_str());
}

std::string request_error(const std::string& url, int timeout_ms);

using molink::net::classify_tcp_failure;
using molink::net::classify_tls_failure;
using molink::net::dial_failure;
using molink::net::dial_failure_name;
using molink::net::dial_line;
using molink::net::dial_order;
using molink::net::apply_dial_settings;
using molink::net::dial_counter;
using molink::net::dial_family;
using molink::net::dial_family_preference;
using molink::net::dial_ipv6_allowed;
using molink::net::dial_ipv6_headstart_ms;
using molink::net::dial_preference;
using molink::net::dial_probe_every;
using molink::net::dial_tries_ipv6_first;
using molink::net::note_dial_family;
using molink::net::dial_plan;
using molink::net::dial_next;
using molink::net::dial_policy;
using molink::net::dial_retry_delay_ms;
using molink::net::parse_millis_setting;
using molink::net::pending_backoff_ms;
using molink::net::pending_failure_line;
using molink::net::is_loopback_text;
using molink::net::loopback_retry_address;
using molink::net::tcp_begin_line;
using molink::net::tcp_error_line;
using molink::net::tcp_ok_line;
using molink::net::tls_error_line;
using molink::net::tls_ok_line;

// ---------------------------------------------------------------------------
// Loopback retry after a below-TLS failure (issue #13)
// ---------------------------------------------------------------------------

void test_loopback_retry() {
  const std::vector<std::string> v4{"60.162.238.12"};
  const std::vector<std::string> v6{"240e:370:501:9e21::1"};
  const std::vector<std::string> both{"60.162.238.12", "240e:370:501:9e21::1"};

  expect(loopback_retry_address(dial_failure::refused, v4,
                                "molink.ssvr.top") == "127.0.0.1",
         "a refused public address retries on IPv4 loopback");
  expect(loopback_retry_address(dial_failure::timeout, v4,
                                "molink.ssvr.top") == "127.0.0.1",
         "a timed-out public address retries on IPv4 loopback");
  expect(loopback_retry_address(dial_failure::unreachable, v4,
                                "192.168.2.112") == "127.0.0.1",
         "an unreachable local LAN address retries on loopback");
  expect(loopback_retry_address(dial_failure::refused, v6, "molink.ssvr.top") ==
             "::1",
         "an IPv6-only resolution retries on IPv6 loopback");
  expect(loopback_retry_address(dial_failure::timeout, both,
                                "molink.ssvr.top") == "::1",
         "the loopback family follows the last address tried");

  expect(loopback_retry_address(dial_failure::certificate, v4,
                                "molink.ssvr.top").empty(),
         "a certificate failure proves a listener answered: no retry");
  expect(loopback_retry_address(dial_failure::handshake, v4,
                                "molink.ssvr.top").empty(),
         "a handshake failure is not a routing problem");
  expect(loopback_retry_address(dial_failure::reset, v4,
                                "molink.ssvr.top").empty(),
         "a reset means the peer answered: no retry");
  expect(loopback_retry_address(dial_failure::none, v4, "molink.ssvr.top")
             .empty(),
         "no failure means no retry");
  expect(loopback_retry_address(dial_failure::refused, v4, "127.0.0.1").empty(),
         "a URL that already names loopback does not retry on itself");
  expect(loopback_retry_address(dial_failure::refused, v4, "localhost").empty(),
         "the localhost name does not retry on loopback either");
  expect(loopback_retry_address(dial_failure::refused, {"127.0.0.1"},
                                "molink.ssvr.top")
             .empty(),
         "an already dialled loopback address is not dialled twice");

  expect(is_loopback_text("127.0.0.1") && is_loopback_text("127.1.2.3") &&
             is_loopback_text("::1") && is_loopback_text("localhost") &&
             is_loopback_text("[::1]"),
         "the loopback spellings are recognised");
  expect(!is_loopback_text("192.168.2.112") &&
             !is_loopback_text("240e:370:501:9e21::1"),
         "a LAN address is not loopback");
}

// ---------------------------------------------------------------------------
// The three failures from the task, as pure classifications
// ---------------------------------------------------------------------------

void test_handshake_timeout() {
  // libuvcpp reports its own handshake guard as UV_ETIMEDOUT with no
  // verification text; the driver reports its own bound the same way.
  expect(classify_tls_failure(UV_ETIMEDOUT, 0, "") == dial_failure::timeout,
         "a TLS handshake timeout classifies as timeout");
  expect(classify_tls_failure(UV_ETIMEDOUT, 0, "no TLS session") ==
             dial_failure::timeout,
         "\"no TLS session\" does not turn a timeout into a cert failure");

  dial_line line;
  line.address = "60.162.238.12";
  line.sni = "molink.ssvr.top";
  line.status = UV_ETIMEDOUT;
  line.ms = 10001;
  line.reason = "connection timed out";
  line.attempt = 2;
  line.attempts = 2;
  const std::string text = tls_error_line(line, dial_failure::timeout);
  expect_contains(text, "stage=tls", "a timeout names the tls stage");
  expect_contains(text, "dns=60.162.238.12", "the dialled address is present");
  expect_contains(text, "tls_error=-110", "the numeric code is present");
  expect_contains(text, "-110 10001ms", "the handshake duration is present");
  expect_contains(text, "kind=timeout", "the kind names the timeout");
  expect_contains(text, "sni=molink.ssvr.top", "the SNI target is reported");
  expect_contains(text, "attempt=2/2", "the attempt counter is reported");
  expect_missing(text, "tls_ok", "a failure never claims tls_ok");
  expect_missing(text, "ssl=", "no bracket can be mistaken for a failure");
}

void test_certificate_failure() {
  const std::string verify = "unable to get local issuer certificate";
  expect(classify_tls_failure(UV_EPROTO, 1, verify) ==
             dial_failure::certificate,
         "a verification failure classifies as certificate");
  // OpenSSL's SSL_ERROR_SSL is 1; the verify text is what separates it from a
  // bare protocol error.
  expect(classify_tls_failure(UV_EPROTO, 1, "") == dial_failure::handshake,
         "a protocol error without verify text is a handshake failure");

  dial_line line;
  line.address = "127.0.0.1";
  line.sni = "localhost";
  line.status = UV_EPROTO;
  line.ssl_error = 1;
  line.ms = 37;
  line.reason = "protocol error";
  line.verify = "unable_to_get_local_issuer_certificate";
  const std::string text = tls_error_line(line, dial_failure::certificate);
  expect_contains(text, "tls_error=-71/ssl=1",
                  "the certificate failure carries both numbers");
  expect_contains(text, "kind=certificate",
                  "the kind names the certificate failure");
  expect_contains(text, "verify=unable_to_get_local_issuer_certificate",
                  "the OpenSSL reason survives into the line");
}

void test_connection_reset() {
  expect(classify_tls_failure(UV_ECONNRESET, 0, "") == dial_failure::reset,
         "a reset mid-handshake classifies as reset");
  expect(classify_tls_failure(UV_EOF, 0, "") == dial_failure::handshake,
         "a peer hang-up classifies as handshake");
  expect(classify_tcp_failure(UV_ECONNRESET) == dial_failure::reset,
         "a reset before TCP is up is still a reset");

  dial_line line;
  line.address = "60.162.238.12";
  line.status = UV_ECONNRESET;
  line.ms = 12;
  line.reason = "connection reset by peer";
  const std::string text = tls_error_line(line, dial_failure::reset);
  expect_contains(text, "tls_error=-104", "the reset keeps its code");
  expect_contains(text, "kind=reset", "the kind names the reset");
  // The line the p2p poll used to print was exactly "-104" and nothing else.
  const std::string pending =
      pending_failure_line("server request failed (-104)");
  expect_contains(pending, "stage=send", "the poll line names a stage");
  expect_contains(pending, "code=reset", "the poll line names the reset");
}

void test_stage_split() {
  dial_line line;
  line.address = "240e:390:9064:b582::e3c";
  line.sni = "molink.ssvr.top";
  line.ms = 21;
  line.attempt = 1;
  line.attempts = 2;
  line.fallback_next = true;

  const std::string begin = tcp_begin_line(line);
  expect_contains(begin, "stage=tcp dns=240e:390:9064:b582::e3c tcp_begin",
                  "tcp_begin names the stage and the address");
  expect_contains(begin, "sni=molink.ssvr.top",
                  "tcp_begin already names the SNI target");

  const std::string ok = tcp_ok_line(line);
  expect_contains(ok, "tcp=ok 21ms", "tcp_ok carries the TCP duration");
  expect_contains(ok, "tls_begin", "tcp_ok hands over to tls_begin");
  expect_contains(ok, "attempt=1/2 fallback=next",
                  "a failed IPv6-first attempt announces the IPv4 fallback");

  // An IP-literal URL has no legal SNI name; the field is omitted, not empty.
  dial_line literal;
  literal.address = "127.0.0.1";
  literal.ms = 1;
  expect_missing(tcp_begin_line(literal), "sni=",
                 "an IP literal does not print an SNI claim");
  expect(!molink::net::is_sni_name("127.0.0.1"),
         "an IPv4 literal is not an SNI name");
  expect(!molink::net::is_sni_name("2001:db8::1"),
         "an IPv6 literal is not an SNI name");
  expect(molink::net::is_sni_name("molink.ssvr.top"),
         "a host name is an SNI name");

  dial_line tls;
  tls.address = "60.162.238.12";
  tls.sni = "molink.ssvr.top";
  tls.alpn = "http_1.1";
  tls.ms = 58;
  tls.attempt = 2;
  tls.attempts = 2;
  const std::string tls_ok = tls_ok_line(tls);
  expect_contains(tls_ok, "stage=tls dns=60.162.238.12 tls_ok 58ms",
                  "tls_ok carries the handshake duration");
  expect_contains(tls_ok, "alpn=http_1.1", "tls_ok reports the ALPN result");
  expect_missing(tls_ok, "tls_error", "a success never carries an error code");

  dial_line refused;
  refused.address = "240e:390:9064:b582::e3c";
  refused.status = UV_ECONNREFUSED;
  refused.ms = 19;
  refused.reason = "connection refused";
  refused.attempt = 1;
  refused.attempts = 2;
  refused.fallback_next = true;
  const std::string error = tcp_error_line(refused, dial_failure::refused);
  expect_contains(error, "stage=tcp", "a pre-TCP failure names the tcp stage");
  expect_contains(error, "tcp_error=-111", "the refusal keeps its code");
  expect_contains(error, "kind=refused", "the refusal is classified");
  expect_contains(error, "fallback=next", "the refusal announces the fallback");
}

// ---------------------------------------------------------------------------
// Fallback order and pacing
// ---------------------------------------------------------------------------

void test_fallback_order() {
  const std::vector<std::string> resolved = {
      "240e:390:9064:b582::e3c", "60.162.238.12"};
  const std::vector<std::string> ordered = dial_order(resolved);
  expect(ordered.size() == 2, "both resolved addresses are kept");
  expect(ordered[0] == "240e:390:9064:b582::e3c",
         "the resolver's first answer is tried first");
  expect(ordered[1] == "60.162.238.12",
         "the resolver's second answer is the fallback");

  // The preferred family goes first, but the resolver's ranking is kept
  // inside each family: an IPv4-first list is lifted to IPv6 while IPv6 is
  // still trusted.
  const std::vector<std::string> v4_first = {"60.162.238.12", "240e:390:9064:b582::e3c"};
  expect(dial_order(v4_first)[0] == "240e:390:9064:b582::e3c",
         "the preferred family is lifted to the front");
  expect(dial_order(v4_first, false)[0] == "60.162.238.12",
         "asking for IPv4 first keeps IPv4 at the front");
  expect(dial_order(resolved, false)[0] == "60.162.238.12",
         "an IPv6-first list can be reordered to IPv4 on request");

  // Family memory: once IPv4 carries the dial, IPv6 only gets a periodic
  // re-probe instead of the first attempt on every reconnect.
  const int saved_family = dial_family().load();
  note_dial_family(false);
  expect(!dial_tries_ipv6_first(), "IPv4 wins the attempt right after it worked");
  bool reprobe = false;
  for (unsigned i = 0; i < dial_probe_every(); ++i) {
    if (dial_tries_ipv6_first()) reprobe = true;
  }
  expect(reprobe, "IPv6 is re-probed while IPv4 is in use");
  note_dial_family(true);
  expect(dial_tries_ipv6_first(), "a working IPv6 takes the first attempt back");
  dial_family().store(saved_family);

  // Duplicates and blanks are dropped; brackets are stripped.
  const std::vector<std::string> messy = {"", "1.2.3.4", "1.2.3.4",
                                          "[2001:db8::1]"};
  const std::vector<std::string> clean = dial_order(messy);
  expect(clean.size() == 2, "duplicates and empties are dropped");
  expect(clean[0] == "2001:db8::1",
         "the preferred family is first and brackets are stripped");
  expect(clean[1] == "1.2.3.4", "the other family follows");

  dial_plan plan;
  plan.addresses = ordered;
  expect(dial_next(plan) == "240e:390:9064:b582::e3c",
         "the plan dials the first address");
  expect(dial_next(plan) == "60.162.238.12",
         "then falls back to the second");
  expect(dial_next(plan).empty(), "then the plan is exhausted");

  // A transient failure waits; a definite one does not.
  expect(dial_retry_delay_ms(dial_failure::timeout, 250) == 250,
         "a timeout backs off before the fallback");
  expect(dial_retry_delay_ms(dial_failure::reset, 250) == 250,
         "a reset backs off before the fallback");
  expect(dial_retry_delay_ms(dial_failure::refused, 250) == 0,
         "a refusal moves to the next address at once");
  expect(dial_retry_delay_ms(dial_failure::unreachable, 250) == 0,
         "an unreachable address moves on at once");
  expect(dial_retry_delay_ms(dial_failure::timeout, 0) == 0,
         "backoff=0 disables the pause");
}

// The three address-family policies, driven through the runtime settings the
// settings page writes. Environment variables can still pin the values.
void test_network_family_policy() {
  ::unsetenv("MOLINK_NET_IPV6");
  ::unsetenv("MOLINK_NET_FAMILY_PREFERENCE");
  ::unsetenv("MOLINK_DIAL_IPV6_HEADSTART_MS");
  ::unsetenv("MOLINK_DIAL_IPV6_PROBE_EVERY");

  const std::vector<std::string> resolved = {
      "240e:390:9064:b582::e3c", "60.162.238.12"};
  const std::vector<std::string> v4_first = {
      "60.162.238.12", "240e:390:9064:b582::e3c"};
  const std::vector<std::string> v6_only = {"240e:390:9064:b582::e3c"};

  // auto: existing behavior - IPv6 first with a 1 s head start, family memory
  // and a periodic re-probe while IPv4 carries the dial.
  apply_dial_settings(true, "auto");
  dial_family().store(0);
  dial_counter().store(0);
  expect(dial_preference() == dial_family_preference::automatic,
         "auto is the runtime policy");
  expect(dial_tries_ipv6_first(), "auto starts on IPv6 when no family is known");
  expect(dial_ipv6_headstart_ms() == 1000,
         "auto gives IPv6 the default 1 s head start");
  expect(dial_order(resolved).front() == "240e:390:9064:b582::e3c",
         "auto puts IPv6 first");
  expect(dial_order(v4_first).front() == "240e:390:9064:b582::e3c",
         "auto lifts IPv6 ahead of an IPv4-first resolver answer");

  ::setenv("MOLINK_DIAL_IPV6_HEADSTART_MS", "250", 1);
  expect(dial_ipv6_headstart_ms() == 250,
         "the head start environment variable still overrides auto");
  ::unsetenv("MOLINK_DIAL_IPV6_HEADSTART_MS");

  ::setenv("MOLINK_DIAL_IPV6_PROBE_EVERY", "4", 1);
  note_dial_family(false);
  dial_counter().store(0);
  expect(!dial_tries_ipv6_first(), "IPv4 wins the attempt after it worked");
  bool reprobe = false;
  for (int i = 0; i < 4; ++i) {
    reprobe = dial_tries_ipv6_first() || reprobe;
  }
  expect(reprobe, "auto re-probes IPv6 every configured number of dials");
  ::unsetenv("MOLINK_DIAL_IPV6_PROBE_EVERY");

  // ipv6 priority: always IPv6 first, family memory is ignored, no short head
  // start (the dial's full timeout is used), even if the env names one.
  apply_dial_settings(true, "ipv6");
  note_dial_family(false);
  expect(dial_preference() == dial_family_preference::ipv6,
         "ipv6 is the runtime policy");
  expect(dial_tries_ipv6_first(),
         "ipv6 preference ignores the remembered IPv4 family");
  expect(dial_order(v4_first).front() == "240e:390:9064:b582::e3c",
         "ipv6 preference puts IPv6 first");
  expect(dial_ipv6_headstart_ms() == 0,
         "ipv6 preference disables the short head start");
  ::setenv("MOLINK_DIAL_IPV6_HEADSTART_MS", "500", 1);
  expect(dial_ipv6_headstart_ms() == 0,
         "an env head start cannot shorten the ipv6-preference timeout");
  ::unsetenv("MOLINK_DIAL_IPV6_HEADSTART_MS");
  ::setenv("MOLINK_DIAL_IPV6_PROBE_EVERY", "0", 1);
  expect(dial_tries_ipv6_first(),
         "ipv6 preference does not depend on the re-probe interval");
  ::unsetenv("MOLINK_DIAL_IPV6_PROBE_EVERY");

  // ipv4 priority: always IPv4 first and never re-probe IPv6.
  apply_dial_settings(true, "ipv4");
  note_dial_family(true);
  expect(dial_preference() == dial_family_preference::ipv4,
         "ipv4 is the runtime policy");
  expect(dial_order(resolved).front() == "60.162.238.12",
         "ipv4 preference puts IPv4 first");
  expect(dial_order(resolved, true).front() == "60.162.238.12",
         "ipv4 preference still filters/orders through the runtime policy");
  expect(dial_ipv6_headstart_ms() == 0,
         "ipv4 preference never uses an IPv6 head start");
  bool ever_ipv6 = false;
  for (int i = 0; i < 50; ++i) {
    ever_ipv6 = dial_tries_ipv6_first() || ever_ipv6;
  }
  expect(!ever_ipv6, "ipv4 preference never re-probes IPv6");

  // IPv6 disabled: IPv6 literals are filtered out, an IPv6-only resolution is
  // emptied, and no IPv6 attempt or head start can be produced.
  apply_dial_settings(false, "ipv6");
  expect(!dial_ipv6_allowed(), "the runtime switch turns IPv6 off");
  expect(!dial_tries_ipv6_first(), "IPv6 disabled never starts on IPv6");
  expect(dial_ipv6_headstart_ms() == 0,
         "IPv6 disabled has no IPv6 head start");
  expect(dial_order(resolved).size() == 1 &&
             dial_order(resolved).front() == "60.162.238.12",
         "IPv6 literals are removed when IPv6 is disabled");
  expect(dial_order(v6_only).empty(),
         "an IPv6-only address list becomes empty when IPv6 is disabled");

  ::setenv("MOLINK_NET_IPV6", "0", 1);
  apply_dial_settings(true, "auto");
  expect(!dial_ipv6_allowed(), "MOLINK_NET_IPV6=0 overrides the setting");
  expect(dial_order(resolved).size() == 1 &&
             dial_order(resolved).front() == "60.162.238.12",
         "the environment pin also filters IPv6 literals");
  ::unsetenv("MOLINK_NET_IPV6");

  apply_dial_settings(false, "auto");
  ::setenv("MOLINK_NET_IPV6", "1", 1);
  expect(dial_ipv6_allowed(),
         "MOLINK_NET_IPV6=1 overrides a disabled persisted setting");
  ::unsetenv("MOLINK_NET_IPV6");
  const std::string error = request_error("http://[::1]:9", 1500);
  expect_contains(error, "no usable address family (IPv6 disabled)",
                  "an IPv6-only target reports the explicit disabled error");

  // Restore defaults for the live tests that follow.
  apply_dial_settings(true, "auto");
  dial_family().store(0);
  dial_counter().store(0);
}

void test_settings_and_backoff() {
  dial_policy policy;
  expect(policy.handshake_timeout_ms == 10000,
         "the handshake bound defaults to the server's 10 s");
  expect(parse_millis_setting(nullptr, 10000, 1000, 60000) == 10000,
         "an unset variable keeps the default");
  expect(parse_millis_setting("", 10000, 1000, 60000) == 10000,
         "an empty variable keeps the default");
  expect(parse_millis_setting("15000", 10000, 1000, 60000) == 15000,
         "a numeric variable overrides the default");
  expect(parse_millis_setting("10", 10000, 1000, 60000) == 1000,
         "a too-small value is clamped up");
  expect(parse_millis_setting("999999", 10000, 1000, 60000) == 60000,
         "a too-large value is clamped down");
  expect(parse_millis_setting("12ms", 10000, 1000, 60000) == 10000,
         "junk keeps the default");

  expect(pending_backoff_ms(0) == 0, "no backoff before any failure");
  expect(pending_backoff_ms(1) == 1000, "the first failure waits 1 s");
  expect(pending_backoff_ms(2) == 2000, "the second waits 2 s");
  expect(pending_backoff_ms(3) == 4000, "the third waits 4 s");
  expect(pending_backoff_ms(4) == 8000, "the fourth waits 8 s");
  expect(pending_backoff_ms(5) == 15000, "the cap is 15 s");
  expect(pending_backoff_ms(100) == 15000, "the cap holds after many failures");
}

void test_pending_stage_mapping() {
  expect(pending_failure_line(
             "could not connect to the server: the certificate check failed")
                 .find("stage=tls_cert") != std::string::npos,
         "a certificate failure maps to tls_cert");
  expect(pending_failure_line(
             "could not connect to the server: the TLS handshake failed")
                 .find("code=handshake") != std::string::npos,
         "a handshake failure maps to the handshake code");
  expect(pending_failure_line("server request timed out")
                 .find("code=timeout") != std::string::npos,
         "a send timeout maps to the timeout code");
  expect(pending_failure_line("could not resolve the server host")
                 .find("stage=dns") != std::string::npos,
         "a resolver failure maps to the dns stage");
}

// ---------------------------------------------------------------------------
// The real request path writes the stage lines out
// ---------------------------------------------------------------------------

int closed_port() {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
    ::close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
    ::close(fd);
    return 0;
  }
  ::close(fd);
  return ntohs(addr.sin_port);
}

/// A listener that accepts a connection and closes it without speaking TLS.
class closing_listener {
 public:
  closing_listener() = default;
  ~closing_listener() { stop(); }

  bool start() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) return false;
    int on = 1;
    ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
      return false;
    }
    if (::listen(fd_, 8) != 0) return false;
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      return false;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() {
    running_.store(false);
    if (fd_ >= 0) {
      ::shutdown(fd_, SHUT_RDWR);
      ::close(fd_);
      fd_ = -1;
    }
    if (thread_.joinable()) thread_.join();
  }

  int port() const { return port_; }

 private:
  void run() {
    while (running_.load()) {
      const int client = ::accept(fd_, nullptr, nullptr);
      if (client < 0) return;
      ::close(client);
    }
  }

  int fd_ = -1;
  int port_ = 0;
  std::atomic<bool> running_{true};
  std::thread thread_;
};

std::string request_error(const std::string& url, int timeout_ms) {
  molink::directory_http_request request;
  request.url = url;
  request.path = "/v1/health";
  request.timeout_ms = timeout_ms;
  molink::directory_http_result result;
  std::string error;
  const bool ok = molink::directory_http_execute(request, result, error);
  if (ok) return "<unexpected success>";
  return error;
}

/// Writes the process's stderr to `path` for the lifetime of the object, so
/// the stage lines `tlog()` emits can be read back. All directory logging on
/// this path happens on the calling thread, so a single redirect is enough.
class stderr_capture {
 public:
  explicit stderr_capture(const std::string& path) : path_(path) {
    std::fflush(stderr);
    saved_ = ::dup(fileno(stderr));
    const int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0600);
    if (fd >= 0) {
      ::dup2(fd, fileno(stderr));
      ::close(fd);
    }
  }

  ~stderr_capture() {
    std::fflush(stderr);
    if (saved_ >= 0) {
      ::dup2(saved_, fileno(stderr));
      ::close(saved_);
    }
  }

  std::string text() const {
    std::fflush(stderr);
    std::FILE* file = std::fopen(path_.c_str(), "rb");
    if (file == nullptr) return std::string();
    std::string out;
    char buffer[4096];
    std::size_t got = 0;
    while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
      out.append(buffer, got);
    }
    std::fclose(file);
    return out;
  }

 private:
  std::string path_;
  int saved_ = -1;
};

void test_live_refused_writes_stage() {
  const int port = closed_port();
  expect(port > 0, "a closed port was obtained");
  if (port <= 0) return;
  const std::string path = "/tmp/molink-directory-stage-refused.log";
  std::string error;
  std::string logged;
  {
    stderr_capture capture(path);
    error = request_error("https://127.0.0.1:" + std::to_string(port), 1500);
    logged = capture.text();
  }
  expect_contains(error, "connection refused",
                  "a real refused connect reports connection refused");
  expect_contains(logged, "stage=tcp dns=127.0.0.1 tcp_begin",
                  "the refused connect logs the tcp stage");
  expect_contains(logged, "tcp_error=-111", "the refusal carries its code");
  expect_contains(logged, "kind=refused", "the refusal is classified");
  expect_missing(logged, "tls_ok", "a refusal never reports tls_ok");
  std::remove(path.c_str());
}

void test_live_handshake_writes_stage() {
  closing_listener listener;
  expect(listener.start(), "the plain-TCP listener started");
  if (listener.port() <= 0) return;
  const std::string path = "/tmp/molink-directory-stage-handshake.log";
  std::string error;
  std::string logged;
  {
    stderr_capture capture(path);
    error = request_error(
        "https://127.0.0.1:" + std::to_string(listener.port()), 1500);
    logged = capture.text();
  }
  listener.stop();
  expect_contains(error, "TLS handshake failed",
                  "a peer that closes mid-handshake reports the handshake");
  expect_contains(logged, "tcp=ok", "the socket came up before the handshake");
  expect_contains(logged, "tls_begin", "the log marks the handshake start");
  expect_contains(logged, "tls_error=", "the failed handshake carries a code");
  expect_contains(logged, "kind=", "the failed handshake carries a kind");
  expect_missing(logged, "tls_ok", "a failed handshake never reports tls_ok");
  std::remove(path.c_str());
}

}  // namespace

int main() {
  test_handshake_timeout();
  test_certificate_failure();
  test_connection_reset();
  test_loopback_retry();
  test_stage_split();
  test_fallback_order();
  test_network_family_policy();
  test_settings_and_backoff();
  test_pending_stage_mapping();
  test_live_refused_writes_stage();
  test_live_handshake_writes_stage();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

#else

int main() {
  std::printf("0 checks, 0 failures (POSIX-only test)\n");
  return 0;
}

#endif
