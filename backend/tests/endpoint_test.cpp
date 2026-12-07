// Endpoint text: what counts as a host, what counts as a port, and which
// addresses are loopback/private. Pure inet_pton plus string work, so the
// grammar is pinned here instead of at whichever call site happens to dial it.
#include <cstdint>
#include <cstdio>
#include <string>

#include "net/endpoint.h"

namespace {

using molink::net::address_family;
using molink::net::endpoint;
using molink::net::format_endpoint;
using molink::net::is_loopback_address;
using molink::net::is_private_address;
using molink::net::parse_endpoint;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

/// Parse and assert host/port/family in one go.
void expect_endpoint(const std::string& text, const char* host,
                     std::uint16_t port, address_family family,
                     const char* description) {
  endpoint parsed;
  const bool ok = parse_endpoint(text, parsed);
  expect(ok, description);
  if (!ok) return;
  if (parsed.host != host) {
    std::fprintf(stderr, "  host: got \"%s\", want \"%s\"\n",
                 parsed.host.c_str(), host);
    expect(false, description);
    return;
  }
  if (parsed.port != port) {
    std::fprintf(stderr, "  port: got %u, want %u\n",
                 static_cast<unsigned>(parsed.port),
                 static_cast<unsigned>(port));
    expect(false, description);
    return;
  }
  expect(parsed.family == family, description);
}

void expect_reject(const std::string& text, const char* description) {
  endpoint parsed;
  expect(!parse_endpoint(text, parsed), description);
}

void test_socket_style_pair() {
  expect_endpoint("192.168.2.112:28418", "192.168.2.112", 28418,
                  address_family::ipv4, "v4 with port");
  expect_endpoint("192.168.2.112", "192.168.2.112", 0, address_family::ipv4,
                  "bare v4 has no port");
  expect_endpoint("10.0.0.1:1", "10.0.0.1", 1, address_family::ipv4,
                  "lowest usable port");
  expect_endpoint("10.0.0.1:65535", "10.0.0.1", 65535, address_family::ipv4,
                  "highest usable port");
  expect_endpoint(" 10.0.0.1:80 ", "10.0.0.1", 80, address_family::ipv4,
                  "surrounding whitespace is trimmed");
}

void test_bracketed_v6() {
  expect_endpoint("[::1]:28418", "::1", 28418, address_family::ipv6,
                  "bracketed loopback with port");
  expect_endpoint("[::1]", "::1", 0, address_family::ipv6,
                  "bracketed loopback");
  expect_endpoint("[2001:db8::1]:28418", "2001:db8::1", 28418,
                  address_family::ipv6, "bracketed documentation address");
  expect_endpoint("[fe80::1%eth0]:28418", "fe80::1%eth0", 28418,
                  address_family::ipv6, "scope id survives in brackets");
}

void test_bare_v6() {
  expect_endpoint("::1", "::1", 0, address_family::ipv6, "bare ::1");
  expect_endpoint("2001:db8::1", "2001:db8::1", 0, address_family::ipv6,
                  "bare v6 does not eat the last group as a port");
  expect_endpoint("fe80::1%eth0", "fe80::1%eth0", 0, address_family::ipv6,
                  "bare v6 keeps its scope id");
  expect_endpoint("::", "::", 0, address_family::ipv6,
                  "the unspecified address parses");
  // The socket-style spelling: libjuice prints a peer as "host:port" without
  // brackets, so the last group has to be read as the port.
  expect_endpoint("2001:db8::1:28418", "2001:db8::1", 28418,
                  address_family::ipv6, "socket-style v6 pair");
  expect_endpoint("::1:28418", "::1", 28418, address_family::ipv6,
                  "socket-style loopback pair");
}

void test_names() {
  expect_endpoint("molink.example.com:28418", "molink.example.com", 28418,
                  address_family::name, "name with port");
  expect_endpoint("molink.example.com", "molink.example.com", 0,
                  address_family::name, "bare name");
  expect_endpoint("localhost", "localhost", 0, address_family::name,
                  "localhost is a name, not a literal");
}

void test_rejects() {
  expect_reject("", "empty text");
  expect_reject("   ", "whitespace only");
  expect_reject("[::1", "unclosed bracket");
  expect_reject("[::1]:", "bracket with an empty port");
  expect_reject("[::1]:0", "port 0 names nothing");
  expect_reject("[::1]:65536", "port above 65535");
  expect_reject("[192.168.2.112]:80", "brackets around IPv4");
  expect_reject("192.168.2.112:0", "v4 port 0");
  expect_reject("192.168.2.112:", "v4 with an empty port");
  expect_reject("host:http", "a named service is not a port");
  expect_reject("2001:db8::zz", "malformed v6 is not a name either");
  expect_reject("two words", "internal whitespace");
  expect_reject("user@host", "userinfo is not a host");
}

void test_default_port() {
  endpoint parsed;
  expect(parse_endpoint("::1", 28418, parsed), "default port applies");
  expect(parsed.port == 28418, "default port is the parsed port");
  expect(parse_endpoint("[::1]:9000", 28418, parsed),
         "explicit port beats the default");
  expect(parsed.port == 9000, "explicit port kept");
  expect(parse_endpoint("2001:db8::1", 28418, parsed),
         "bare v6 takes the default port");
  expect(parsed.port == 28418, "bare v6 default port");
}

void test_format_round_trip() {
  endpoint parsed;
  expect(parse_endpoint("192.168.2.112:28418", parsed), "v4 parses");
  expect(format_endpoint(parsed) == "192.168.2.112:28418",
         "v4 formats unchanged");
  expect(parse_endpoint("::1", parsed), "v6 parses");
  parsed.port = 28418;
  expect(format_endpoint(parsed) == "[::1]:28418", "v6 gets brackets");
  expect(parse_endpoint(format_endpoint(parsed), parsed),
         "formatted v6 parses again");
  expect(parsed.host == "::1" && parsed.port == 28418,
         "formatted v6 round trips");
  parsed.port = 0;
  expect(format_endpoint(parsed) == "::1", "no port, no brackets");
  parsed.host = "[::1]";
  parsed.port = 28418;
  expect(format_endpoint(parsed) == "[::1]:28418",
         "an already bracketed host is not bracketed twice");
}

void test_loopback() {
  expect(is_loopback_address("127.0.0.1"), "127.0.0.1 is loopback");
  expect(is_loopback_address("127.9.8.7"), "all of 127/8 is loopback");
  expect(is_loopback_address("::1"), "::1 is loopback");
  expect(is_loopback_address("[::1]:9000"), "brackets are ignored");
  expect(is_loopback_address("::ffff:127.0.0.1"),
         "v4-mapped loopback is loopback");
  expect(is_loopback_address("localhost"), "localhost is loopback");
  expect(!is_loopback_address("192.168.2.112"), "LAN address is not loopback");
  expect(!is_loopback_address("::2"), "::2 is not loopback");
  expect(!is_loopback_address("::ffff:192.168.2.112"),
         "v4-mapped LAN address is not loopback");
  expect(!is_loopback_address("relay"), "a word is not loopback");
  expect(!is_loopback_address(""), "empty is not loopback");
}

void test_private() {
  expect(is_private_address("10.1.2.3"), "10/8 is private");
  expect(is_private_address("172.16.0.1"), "172.16/12 starts at .16");
  expect(is_private_address("172.31.255.1"), "172.16/12 ends at .31");
  expect(!is_private_address("172.15.0.1"), "172.15 is outside 172.16/12");
  expect(!is_private_address("172.32.0.1"), "172.32 is outside 172.16/12");
  expect(is_private_address("192.168.2.112"), "192.168/16 is private");
  expect(is_private_address("169.254.10.1"), "169.254/16 is private");
  expect(is_private_address("127.0.0.1"), "loopback counts as private");
  expect(!is_private_address("8.8.8.8"), "a public v4 is not private");
  expect(is_private_address("fd12:3456::1"), "fd00::/8 is inside fc00::/7");
  expect(is_private_address("fe80::1"), "fe80::/10 is private");
  expect(is_private_address("febf::1"), "febf:: is the top of fe80::/10");
  expect(!is_private_address("fec0::1"), "fec0:: is not in fe80::/10");
  expect(!is_private_address("2001:db8::1"), "documentation v6 is not private");
  expect(is_private_address("::ffff:192.168.1.5"),
         "a mapped private v4 counts");
  expect(!is_private_address("::ffff:8.8.8.8"), "a mapped public v4 does not");
  expect(!is_private_address("::"), "the unspecified address is not a target");
}

}  // namespace

int main() {
  test_socket_style_pair();
  test_bracketed_v6();
  test_bare_v6();
  test_names();
  test_rejects();
  test_default_port();
  test_format_round_trip();
  test_loopback();
  test_private();
  if (failures == 0) {
    std::printf("endpoint: %d checks passed\n", checks);
    return 0;
  }
  std::fprintf(stderr, "endpoint: %d/%d checks failed\n", failures, checks);
  return 1;
}
