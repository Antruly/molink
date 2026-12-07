#include "net/endpoint.h"

#include <cstring>
#include <vector>

#if defined(_WIN32)
// winsock2.h must come first, or windows.h brings the old winsock.h and
// sockaddr ends up defined twice.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace molink::net {
namespace {

bool is_space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }

std::string trim(const std::string& text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && is_space(text[begin])) ++begin;
  while (end > begin && is_space(text[end - 1])) --end;
  return text.substr(begin, end - begin);
}

bool parse_v4(const std::string& text, unsigned char bytes[4]) {
  return ::inet_pton(AF_INET, text.c_str(), bytes) == 1;
}

bool parse_v6(const std::string& text, unsigned char bytes[16]) {
  // inet_pton rejects a scope id and anything that is not a literal, so strip
  // the scope before asking and keep it in the host string instead.
  const std::size_t percent = text.find('%');
  const std::string literal = percent == std::string::npos
                                  ? text
                                  : text.substr(0, percent);
  return ::inet_pton(AF_INET6, literal.c_str(), bytes) == 1;
}

bool is_v6(const std::string& text) {
  unsigned char bytes[16] = {};
  return parse_v6(text, bytes);
}

bool is_v4(const std::string& text) {
  unsigned char bytes[4] = {};
  return parse_v4(text, bytes);
}

bool is_v4_mapped(const unsigned char bytes[16]) {
  for (int i = 0; i < 10; ++i) {
    if (bytes[i] != 0) return false;
  }
  return bytes[10] == 0xff && bytes[11] == 0xff;
}

/// RFC 1918 plus the link-local block and loopback, judged on the two bytes
/// that decide membership. Shared by the plain and the v4-mapped path so the
/// two can never drift.
bool v4_private(unsigned char a, unsigned char b) {
  if (a == 10) return true;
  if (a == 172 && (b & 0xf0) == 16) return true;
  if (a == 192 && b == 168) return true;
  if (a == 169 && b == 254) return true;  // link-local (APIPA)
  if (a == 127) return true;
  return false;
}

/// Decimal port in 1..65535. Leading zeros are accepted; anything else is not.
bool parse_port(const std::string& text, std::uint16_t& out) {
  if (text.empty() || text.size() > 5) return false;
  unsigned int value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') return false;
    value = value * 10 + static_cast<unsigned int>(ch - '0');
  }
  if (value == 0 || value > 65535) return false;
  out = static_cast<std::uint16_t>(value);
  return true;
}

/// A host that is not an IP literal: no whitespace, and nothing that would
/// change the meaning of a URL or a path. A colon is not allowed here either —
/// by the time we get here, anything with a colon either parsed above or is a
/// typo ("host:http", "::1:").
bool plausible_name(const std::string& text) {
  if (text.empty()) return false;
  for (const char ch : text) {
    if (is_space(ch)) return false;
    if (ch == ':' || ch == '/' || ch == '?' || ch == '#' || ch == '@') {
      return false;
    }
  }
  return true;
}

address_family classify(const std::string& host) {
  if (is_v4(host)) return address_family::ipv4;
  if (is_v6(host)) return address_family::ipv6;
  return address_family::name;
}

bool address_bytes(const std::string& text, unsigned char bytes[16],
                   int& family) {
  unsigned char v4[4] = {};
  if (parse_v4(text, v4)) {
    std::memset(bytes, 0, 16);
    std::memcpy(bytes + 12, v4, 4);
    family = AF_INET;
    return true;
  }
  if (parse_v6(text, bytes)) {
    family = AF_INET6;
    return true;
  }
  return false;
}

/// The host part of whatever the caller pasted: "[::1]:9000", "[::1]", "::1".
/// Falls back to trimming when the text is not an endpoint at all, so a bare
/// peer address still reaches the classifier.
std::string address_only(const std::string& text) {
  endpoint parsed;
  if (parse_endpoint(text, parsed)) {
    return parsed.host;
  }
  const std::string trimmed = trim(text);
  if (trimmed.size() > 2 && trimmed.front() == '[' &&
      trimmed.back() == ']') {
    return trimmed.substr(1, trimmed.size() - 2);
  }
  return trimmed;
}

}  // namespace

bool parse_endpoint(const std::string& text, endpoint& out) {
  return parse_endpoint(text, 0, out);
}

bool parse_endpoint(const std::string& text, std::uint16_t default_port,
                    endpoint& out) {
  const std::string trimmed = trim(text);
  if (trimmed.empty()) return false;

  endpoint result;
  result.port = default_port;

  if (trimmed.front() == '[') {
    const std::size_t close = trimmed.find(']');
    if (close == std::string::npos) return false;
    const std::string host = trimmed.substr(1, close - 1);
    if (!is_v6(host)) return false;
    result.host = host;
    result.family = address_family::ipv6;
    const std::string rest = trimmed.substr(close + 1);
    if (!rest.empty()) {
      if (rest.front() != ':') return false;
      std::uint16_t port = 0;
      if (!parse_port(rest.substr(1), port)) return false;
      result.port = port;
    }
    out = std::move(result);
    return true;
  }

  // Unbracketed: a trailing ":<port>" wins when the left side is itself a
  // valid IPv6 literal, because that is how socket APIs print a peer.
  const std::size_t colon = trimmed.rfind(':');
  if (colon != std::string::npos) {
    const std::string head = trimmed.substr(0, colon);
    const std::string tail = trimmed.substr(colon + 1);
    std::uint16_t port = 0;
    if (!head.empty() && parse_port(tail, port)) {
      if (is_v6(head) || head.find(':') == std::string::npos) {
        result.host = head;
        result.port = port;
        result.family = classify(head);
        out = std::move(result);
        return true;
      }
    } else if (head.find(':') == std::string::npos) {
      // "host:http", "1.2.3.4:" and friends: the colon promised a port.
      return false;
    }
    // Otherwise the colon belongs to a bare IPv6 literal and falls through.
  }

  if (is_v6(trimmed)) {
    result.host = trimmed;
    result.family = address_family::ipv6;
    out = std::move(result);
    return true;
  }

  if (!plausible_name(trimmed)) return false;
  result.host = trimmed;
  result.family = classify(trimmed);
  out = std::move(result);
  return true;
}

std::string format_endpoint(const endpoint& value) {
  const bool bracketed = value.host.size() > 1 && value.host.front() == '[' &&
                         value.host.back() == ']';
  const std::string host = bracketed
                               ? value.host.substr(1, value.host.size() - 2)
                               : value.host;
  if (value.port == 0) return host;
  const bool bracket = host.find(':') != std::string::npos;
  std::string out;
  out.reserve(host.size() + 8);
  if (bracket) out.push_back('[');
  out += host;
  if (bracket) out.push_back(']');
  out.push_back(':');
  out += std::to_string(value.port);
  return out;
}

bool is_loopback_address(const std::string& text) {
  const std::string host = address_only(text);
  if (host == "localhost") return true;

  unsigned char bytes[16] = {};
  int family = 0;
  if (!address_bytes(host, bytes, family)) return false;
  if (family == AF_INET) return bytes[12] == 127;
  // ::ffff:127.0.0.0/104 is what a v4 peer looks like on a dual-stack socket.
  if (is_v4_mapped(bytes)) return bytes[12] == 127;
  for (std::size_t i = 0; i < 15; ++i) {
    if (bytes[i] != 0) return false;
  }
  return bytes[15] == 1;  // ::1
}

bool is_private_address(const std::string& text) {
  const std::string host = address_only(text);

  unsigned char bytes[16] = {};
  int family = 0;
  if (!address_bytes(host, bytes, family)) return false;

  if (family == AF_INET) return v4_private(bytes[12], bytes[13]);

  if (is_v4_mapped(bytes)) return v4_private(bytes[12], bytes[13]);
  if ((bytes[0] & 0xfe) == 0xfc) return true;  // fc00::/7 unique local
  if (bytes[0] == 0xfe && (bytes[1] & 0xc0) == 0x80) return true;  // fe80::/10
  for (int i = 0; i < 15; ++i) {
    if (bytes[i] != 0) return false;
  }
  return bytes[15] == 1;  // ::1; the unspecified address is not a target
}

}  // namespace molink::net
