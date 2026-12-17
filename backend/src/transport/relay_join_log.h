#pragma once

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace molink {
namespace relay_join {

/// One token for log lines so `reason=...` never swallows the rest.
inline std::string short_reason(const std::string& reason) {
  std::string out;
  out.reserve(reason.size());
  for (const char ch : reason) {
    const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                    ch == '.' || ch == ':';
    out.push_back(ok ? ch : '_');
    if (out.size() >= 60) break;
  }
  return out.empty() ? "unknown" : out;
}

inline std::string token_or_unknown(const std::string& value) {
  if (value.empty()) return "unknown";
  std::string out;
  out.reserve(value.size());
  for (const char ch : value) {
    out.push_back(std::isspace(static_cast<unsigned char>(ch)) ? '_' : ch);
  }
  return out;
}

inline std::string endpoint_text(const std::string& host, int port) {
  if (host.empty()) return "unknown";
  const bool ipv6 = host.find(':') != std::string::npos && host.front() != '[';
  const std::string address = ipv6 ? "[" + host + "]" : host;
  if (port <= 0) return address;
  return address + ":" + std::to_string(port);
}

inline void begin(const std::string& connect_id, const std::string& host,
                  int port, const std::string& protocol) {
  std::fprintf(stderr,
               "relay: join begin connect_id=%s endpoint=%s protocol=%s\n",
               token_or_unknown(connect_id).c_str(),
               endpoint_text(host, port).c_str(),
               token_or_unknown(protocol).c_str());
  std::fflush(stderr);
}

inline void acknowledged(const std::string& connect_id,
                         const std::string& host, int port,
                         const std::string& protocol) {
  std::fprintf(stderr,
               "relay: join acknowledged connect_id=%s endpoint=%s protocol=%s\n",
               token_or_unknown(connect_id).c_str(),
               endpoint_text(host, port).c_str(),
               token_or_unknown(protocol).c_str());
  std::fflush(stderr);
}

inline void ok(const std::string& connect_id, const std::string& host,
               int port, const std::string& protocol) {
  std::fprintf(stderr,
               "relay: join ok connect_id=%s endpoint=%s protocol=%s\n",
               token_or_unknown(connect_id).c_str(),
               endpoint_text(host, port).c_str(),
               token_or_unknown(protocol).c_str());
  std::fflush(stderr);
}

inline void failed(const std::string& connect_id, const std::string& host,
                   int port, const std::string& protocol,
                   const std::string& reason) {
  std::fprintf(stderr,
               "relay: join failed reason=%s connect_id=%s endpoint=%s "
               "protocol=%s\n",
               short_reason(reason).c_str(),
               token_or_unknown(connect_id).c_str(),
               endpoint_text(host, port).c_str(),
               token_or_unknown(protocol).c_str());
  std::fflush(stderr);
}

/// Host and port from a relay URL (`wss://host:port/...`), for the WebSocket
/// transport that receives the directory URL rather than a host/port pair.
struct url_parts {
  std::string host;
  int port = 0;
  std::string connect_id;
};

inline url_parts parse_url(const std::string& url) {
  url_parts out;
  std::string rest = url;
  const std::size_t scheme = rest.find("://");
  if (scheme != std::string::npos) {
    const std::string proto = rest.substr(0, scheme);
    out.port = proto == "wss" ? 443 : 80;
    rest.erase(0, scheme + 3);
  }
  const std::size_t query = rest.find('?');
  std::string query_text;
  if (query != std::string::npos) {
    query_text = rest.substr(query + 1);
    rest.erase(query);
  }
  const std::size_t slash = rest.find('/');
  if (slash != std::string::npos) rest.erase(slash);
  const std::size_t at = rest.rfind('@');
  if (at != std::string::npos) rest.erase(0, at + 1);
  if (!rest.empty() && rest.front() == '[') {
    const std::size_t close = rest.find(']');
    if (close != std::string::npos) {
      out.host = rest.substr(1, close - 1);
      if (close + 2 <= rest.size() && rest[close + 1] == ':') {
        out.port = std::atoi(rest.c_str() + close + 2);
      }
    }
  } else {
    const std::size_t colon = rest.rfind(':');
    if (colon != std::string::npos) {
      out.host = rest.substr(0, colon);
      const int parsed = std::atoi(rest.c_str() + colon + 1);
      if (parsed > 0 && parsed <= 65535) out.port = parsed;
    } else {
      out.host = rest;
    }
  }
  // Only the connect_id parameter is needed; tokens stay out of the log.
  std::size_t start = 0;
  while (start < query_text.size()) {
    std::size_t amp = query_text.find('&', start);
    if (amp == std::string::npos) amp = query_text.size();
    const std::string pair = query_text.substr(start, amp - start);
    if (pair.rfind("connect_id=", 0) == 0) {
      out.connect_id = pair.substr(11);
      break;
    }
    start = amp + 1;
  }
  return out;
}

}  // namespace relay_join
}  // namespace molink
