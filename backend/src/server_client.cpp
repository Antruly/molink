#include "server_client.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>

#include "net/device_address.h"
#include "net/directory_http.h"

// directory_address() opens a probe socket; keep the platform headers local to
// this file so the macOS build gets close()/getaddrinfo() declarations too.
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

// The HTTP transport (including its TLS context) lives in
// net/directory_http.cpp; this file only decides *what* to request.

#include "auth_state.h"
#include "identity.h"
#include "settings.h"
#include "transport/tls_pin.h"
#include "util.h"
#include "platform/net_addresses.h"

namespace molink {
namespace {

using nlohmann::json;

constexpr uint64_t kHeartbeatMs = 30000;
constexpr uint64_t kOnlineWindowMs = 75000;
constexpr int kHttpTimeoutMs = 5000;

uint64_t epoch_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch())
          .count());
}

std::string trim(std::string value) {
  while (!value.empty() &&
         (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
          value.back() == '\n')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t')) {
    ++start;
  }
  return value.substr(start);
}

std::string credentials_path() {
  const std::string dir = config_directory();
  if (dir.empty()) return std::string();
  return (std::filesystem::path(dir) / "server.json").string();
}

}  // namespace

server_client::server_client(std::shared_ptr<auth_state> auth,
                             std::shared_ptr<std::atomic<int>> bound_port,
                             std::string version)
    : auth_(std::move(auth)),
      bound_port_(std::move(bound_port)),
      version_(std::move(version)) {}

server_client::~server_client() { stop(); }

void server_client::set_data_ports(int quic_port, int tcp_port) {
  quic_port_ = quic_port;
  tcp_port_ = tcp_port;
}

void server_client::set_tls_identity(std::string cert_pem,
                                     std::string fingerprint) {
  tls_cert_pem_ = std::move(cert_pem);
  tls_fingerprint_ = std::move(fingerprint);
}

bool server_client::lookup_device(const std::string& id, device_lan_info& out,
                                  std::string& error) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    error = registration_unavailable_error();
    return false;
  }
  std::string body;
  int http_status = 0;
  if (!get(credentials.url, "/v1/devices", "id=" + url_encode(id), body,
           http_status, error)) {
    return false;
  }
  if (http_status != 200) {
    error = "the directory answered HTTP " + std::to_string(http_status);
    return false;
  }
  try {
    const json response = json::parse(body);
    // /v1/devices 的顶层就是一台设备。局域网地址（address）、公网地址（host，
    // 旧目录为 peer_ip）与端口共用同一套解析，没带 address 时与旧行为一致。
    out = device_lan_info{};
    out.address = response.value("address", std::string());
    out.port = response.value("port", 0);
    out.quic_port = response.value("quic_port", 0);
    out.tcp_port = response.value("tcp_port", 0);
    out.tls_cert = response.value("tls_cert", std::string());
    out.tls_fingerprint = response.value("tls_fingerprint", std::string());
    // 对外可达地址：新目录用 host，旧目录只有 peer_ip。
    out.host = response.value("host", std::string());
    if (out.host.empty()) out.host = response.value("peer_ip", std::string());
  } catch (...) {
    error = "the directory returned invalid JSON";
    return false;
  }
  return true;
}

void server_client::start() {
  if (running_.exchange(true)) return;
  thread_ = std::thread([this] { run(); });
}

void server_client::stop() {
  if (!running_.exchange(false)) {
    if (thread_.joinable()) thread_.join();
    return;
  }
  if (thread_.joinable()) thread_.join();
}

void server_client::reconfigure() { reconfigure_.store(true); }

server_status server_client::status() const {
  server_status copy;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    copy = status_;
  }
  if (copy.registered &&
      epoch_ms() - copy.last_heartbeat_ms > kOnlineWindowMs) {
    copy.online = false;
  }
  return copy;
}

void server_client::set_state(bool registered, bool online,
                              const std::string& error) {
  std::lock_guard<std::mutex> lock(mutex_);
  status_.registered = registered;
  status_.online = online;
  status_.last_error = error;
  if (error.empty()) {
    status_.last_error_at.clear();
  } else {
    status_.last_error_at = id_register_diagnostics::now_iso8601_utc();
  }
  if (online) status_.last_heartbeat_ms = epoch_ms();
}

void server_client::apply_register_diagnostics(bool registered, bool online) {
  const id_register_status diagnostics = diagnostics_.status();
  std::lock_guard<std::mutex> lock(mutex_);
  status_.registered = registered;
  status_.online = online;
  status_.last_error = diagnostics.last_error;
  status_.last_error_at = diagnostics.last_error_at;
  status_.consecutive_failures = diagnostics.consecutive_failures;
  if (online) status_.last_heartbeat_ms = epoch_ms();
}

std::string server_client::registration_unavailable_error() const {
  std::lock_guard<std::mutex> lock(mutex_);
  if (status_.last_error.empty()) {
    return "not registered with the directory";
  }
  return "not registered with the directory: " + status_.last_error;
}

bool server_client::load_credentials(const std::string& url) {
  const std::string path = credentials_path();
  if (path.empty()) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  json document;
  try {
    in >> document;
  } catch (...) {
    return false;
  }
  if (!document.is_object()) return false;
  if (document.value("url", std::string()) != url) return false;
  const std::string id = document.value("device_id", std::string());
  const std::string token = document.value("token", std::string());
  const std::string display = document.value("display_id", std::string());
  const std::string domain = document.value("domain", std::string());
  const bool domain_valid = document.value("domain_valid", false);
  if (id.empty() || token.empty()) return false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    token_ = token;
    status_.device_id = id;
    status_.display_id = display;
    status_.domain = domain;
    status_.domain_valid = domain_valid && !domain.empty();
    status_.registered = true;
    status_.online = false;
    status_.last_heartbeat_ms = 0;
    status_.last_error.clear();
    status_.last_error_at.clear();
    status_.consecutive_failures = 0;
  }
  diagnostics_.reset();
  return true;
}

void server_client::save_credentials(const std::string& url) {
  const std::string path = credentials_path();
  if (path.empty()) return;
  std::lock_guard<std::mutex> credentials_lock(credentials_mutex_);
  json document;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    document["url"] = url;
    document["device_id"] = status_.device_id;
    document["display_id"] = status_.display_id;
    document["domain"] = status_.domain;
    document["domain_valid"] = status_.domain_valid;
    document["token"] = token_;
  }
  const std::string temporary = path + ".tmp";
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) return;
    out << document.dump(2) << '\n';
    if (!out) return;
  }
  std::error_code ec;
  std::filesystem::rename(temporary, path, ec);
  if (ec) return;
#if !defined(_WIN32)
  std::filesystem::permissions(
      path,
      std::filesystem::perms::owner_read |
          std::filesystem::perms::owner_write,
      std::filesystem::perm_options::replace, ec);
#endif
}

void server_client::clear_credentials() {
  std::lock_guard<std::mutex> lock(mutex_);
  token_.clear();
  status_.registered = false;
  status_.online = false;
  status_.device_id.clear();
  status_.display_id.clear();
  status_.domain.clear();
  status_.domain_valid = false;
  status_.last_heartbeat_ms = 0;
}

bool server_client::set_domain(const std::string& action,
                               const std::string& code, std::string& err) {
  if (action != "join" && action != "rotate") {
    err = "action must be join or rotate";
    return false;
  }
  std::string id;
  std::string token;
  std::string url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = status_.device_id;
    token = token_;
    url = active_url_;
  }
  if (id.empty() || token.empty() || url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = id;
  payload["token"] = token;
  payload["action"] = action;
  if (action == "join") payload["code"] = trim(code);
  std::string body;
  std::string error;
  int http_status = 0;
  if (!post(url, "/v1/devices/domain", "", payload.dump(), body, http_status,
            error)) {
    err = error;
    return false;
  }
  if (http_status == 404) {
    err = "no such domain code";
    return false;
  }
  if (http_status != 200) {
    err = "server returned HTTP " + std::to_string(http_status) +
          (body.empty() ? std::string() : ": " + body.substr(0, 200));
    return false;
  }
  try {
    const json response = json::parse(body);
    const std::string domain = response.value("domain", std::string());
    const bool valid = response.value("domain_valid", false);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      status_.domain = domain;
      status_.domain_valid = valid && !domain.empty();
    }
  } catch (...) {
    err = "the directory returned invalid JSON";
    return false;
  }
  save_credentials(url);
  return true;
}

bool server_client::list_domain_devices(std::vector<domain_peer>& out,
                                        std::string& err) {
  out.clear();
  std::string id;
  std::string token;
  std::string url;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = status_.device_id;
    token = token_;
    url = active_url_;
  }
  if (id.empty() || token.empty() || url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  const std::string query =
      "id=" + url_encode(id) + "&token=" + url_encode(token);
  std::string body;
  std::string error;
  int http_status = 0;
  if (!get(url, "/v1/devices/domain", query, body, http_status, error)) {
    err = error;
    return false;
  }
  if (http_status == 404) {
    err = "no such domain code";
    return false;
  }
  if (http_status != 200) {
    err = "server returned HTTP " + std::to_string(http_status);
    return false;
  }
  try {
    const json response = json::parse(body);
    const std::string domain = response.value("domain", std::string());
    const auto devices = response.find("devices");
    if (devices != response.end() && devices->is_array()) {
      for (const json& item : *devices) {
        domain_peer peer;
        peer.id = item.value("id", std::string());
        peer.display_id = item.value("display_id", std::string());
        peer.name = item.value("name", std::string());
        peer.platform = item.value("platform", std::string());
        peer.avatar = item.value("avatar", std::string());
        peer.host = item.value("address", std::string());
        if (peer.host.empty()) peer.host = item.value("peer_ip", std::string());
        peer.port = item.value("port", 0);
        peer.online = item.value("online", false);
        peer.last_seen_ms =
            item.value("last_seen_ms", static_cast<uint64_t>(0));
        if (!peer.id.empty()) out.push_back(std::move(peer));
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      status_.domain = domain;
      status_.domain_valid = !domain.empty();
    }
  } catch (...) {
    err = "the directory returned invalid JSON";
    return false;
  }
  return true;
}

server_client::signaling_credentials
server_client::signaling_credentials_locked() const {
  signaling_credentials out;
  out.url = active_url_;
  out.device_id = status_.device_id;
  out.token = token_;
  return out;
}

namespace {

signal_session_info parse_signal_session(const json& item) {
  signal_session_info session;
  session.connect_id = item.value("connect_id", std::string());
  const auto from = item.find("from");
  if (from != item.end() && from->is_object()) {
    session.from_id = from->value("id", std::string());
    session.from_name = from->value("name", std::string());
  }
  session.offer = item.value("offer", std::string());
  session.answer = item.value("answer", std::string());
  session.answered = item.value("answered", false);
  session.closed = item.value("closed", false);
  session.expired = item.value("expired", false);
  session.expires_ms = item.value("expires_ms", static_cast<uint64_t>(0));
  for (const char* key : {"from_candidates", "to_candidates"}) {
    const auto values = item.find(key);
    if (values == item.end() || !values->is_array()) continue;
    auto& target = std::string(key) == "from_candidates"
                       ? session.from_candidates
                       : session.to_candidates;
    for (const json& value : *values) {
      if (value.is_string()) target.push_back(value.get<std::string>());
    }
  }
  return session;
}

std::string signal_error_text(const std::string& body, int status) {
  try {
    const json response = json::parse(body);
    const std::string code = response.value("code", std::string());
    const std::string message = response.value("message", std::string());
    if (!code.empty() || !message.empty()) {
      return code + (message.empty() ? std::string() : ": " + message);
    }
  } catch (...) {
  }
  return "server returned HTTP " + std::to_string(status);
}

}  // namespace

bool server_client::signal_create(const std::string& target,
                                  const std::string& offer,
                                  const std::vector<std::string>& candidates,
                                  std::string& connect_id,
                                  std::string& err) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty() || credentials.device_id.empty() ||
      credentials.token.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = credentials.device_id;
  payload["token"] = credentials.token;
  payload["target"] = target;
  payload["offer"] = offer;
  payload["candidates"] = candidates;
  std::string body;
  std::string error;
  int status = 0;
  if (!post(credentials.url, "/v1/connect", "", payload.dump(), body, status,
            error)) {
    err = error;
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  try {
    const json response = json::parse(body);
    connect_id = response.value("connect_id", std::string());
  } catch (...) {
    err = "the directory returned invalid JSON";
    return false;
  }
  if (connect_id.empty()) {
    err = "the directory did not return a connect id";
    return false;
  }
  return true;
}

bool server_client::signal_pending(std::vector<signal_session_info>& out,
                                   std::string& err) {
  out.clear();
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty() || credentials.device_id.empty() ||
      credentials.token.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  const std::string query =
      "id=" + url_encode(credentials.device_id) +
      "&token=" + url_encode(credentials.token);
  std::string body;
  std::string error;
  int status = 0;
  if (!get(credentials.url, "/v1/connect/pending", query, body, status,
           error)) {
    err = error;
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  try {
    const json response = json::parse(body);
    const auto sessions = response.find("sessions");
    if (sessions != response.end() && sessions->is_array()) {
      for (const json& item : *sessions) {
        out.push_back(parse_signal_session(item));
      }
    }
  } catch (...) {
    err = "the directory returned invalid JSON";
    return false;
  }
  return true;
}

bool server_client::signal_answer(const std::string& connect_id,
                                  const std::string& answer,
                                  const std::vector<std::string>& candidates,
                                  std::string& err) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = credentials.device_id;
  payload["token"] = credentials.token;
  payload["connect_id"] = connect_id;
  payload["answer"] = answer;
  payload["candidates"] = candidates;
  std::string body;
  std::string error;
  int status = 0;
  if (!post(credentials.url, "/v1/connect/answer", "", payload.dump(), body,
            status, error)) {
    err = error;
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  return true;
}

bool server_client::signal_status(const std::string& connect_id,
                                  signal_session_info& out,
                                  std::string& err) {
  out = signal_session_info{};
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  const std::string query =
      "id=" + url_encode(credentials.device_id) +
      "&token=" + url_encode(credentials.token) +
      "&connect_id=" + url_encode(connect_id);
  std::string body;
  std::string error;
  int status = 0;
  if (!get(credentials.url, "/v1/connect/status", query, body, status,
           error)) {
    err = error;
    return false;
  }
  if (status == 404) {
    err = "connect_not_found";
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  try {
    const json response = json::parse(body);
    const auto session = response.find("session");
    if (session != response.end() && session->is_object()) {
      out = parse_signal_session(*session);
    }
  } catch (...) {
    err = "the directory returned invalid JSON";
    return false;
  }
  return true;
}

bool server_client::signal_candidates(
    const std::string& connect_id,
    const std::vector<std::string>& candidates, std::string& err) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = credentials.device_id;
  payload["token"] = credentials.token;
  payload["connect_id"] = connect_id;
  payload["candidates"] = candidates;
  std::string body;
  std::string error;
  int status = 0;
  if (!post(credentials.url, "/v1/connect/candidates", "", payload.dump(),
            body, status, error)) {
    err = error;
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  return true;
}

bool server_client::signal_close(const std::string& connect_id,
                                 std::string& err) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    err = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = credentials.device_id;
  payload["token"] = credentials.token;
  payload["connect_id"] = connect_id;
  std::string body;
  std::string error;
  int status = 0;
  if (!post(credentials.url, "/v1/connect/close", "", payload.dump(), body,
            status, error)) {
    err = error;
    return false;
  }
  if (status != 200) {
    err = signal_error_text(body, status);
    return false;
  }
  return true;
}

bool server_client::directory_lookup(const std::string& query,
                                     std::string& body, int& http_status,
                                     std::string& error) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty()) {
    error = registration_unavailable_error();
    return false;
  }
  return get(credentials.url, "/v1/devices", query, body, http_status, error);
}

namespace {

/// Resolve the directory host to a numeric address for the TCP/QUIC relay
/// endpoints (uvcpp_tcp_client takes an address literal, not a hostname).
bool resolve_relay_host(const std::string& host, std::string& out) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo* resolved = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &resolved) != 0 ||
      resolved == nullptr) {
    return false;
  }
  char text[INET6_ADDRSTRLEN] = {};
  bool ok = false;
  if (resolved->ai_family == AF_INET) {
    ok = inet_ntop(AF_INET,
                   &reinterpret_cast<sockaddr_in*>(resolved->ai_addr)->sin_addr,
                   text, sizeof(text)) != nullptr;
  } else if (resolved->ai_family == AF_INET6) {
    ok = inet_ntop(
             AF_INET6,
             &reinterpret_cast<sockaddr_in6*>(resolved->ai_addr)->sin6_addr,
             text, sizeof(text)) != nullptr;
  }
  freeaddrinfo(resolved);
  if (ok) out = text;
  return ok;
}

}  // namespace

bool server_client::relay_create(const std::string& connect_id,
                                 relay_info& out, std::string& error) {
  signaling_credentials credentials;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    credentials = signaling_credentials_locked();
  }
  if (credentials.url.empty() || credentials.device_id.empty() ||
      credentials.token.empty()) {
    error = registration_unavailable_error();
    return false;
  }
  json payload;
  payload["id"] = credentials.device_id;
  payload["token"] = credentials.token;
  payload["connect_id"] = connect_id;
  std::string body;
  int status = 0;
  if (!post(credentials.url, "/v1/connect/relay", "", payload.dump(), body,
            status, error)) {
    return false;
  }
  if (status != 200) {
    error = signal_error_text(body, status);
    return false;
  }
  std::string relay_token;
  json response;
  try {
    response = json::parse(body);
    relay_token = response.value("relay_token", std::string());
  } catch (...) {
    error = "the directory returned invalid JSON";
    return false;
  }
  if (relay_token.empty()) {
    error = "the directory did not return a relay token";
    return false;
  }
  std::string base = credentials.url;
  while (!base.empty() && base.back() == '/') base.pop_back();
  std::string scheme;
  if (base.rfind("https://", 0) == 0) {
    scheme = "wss://";
    base.erase(0, 8);
  } else if (base.rfind("http://", 0) == 0) {
    scheme = "ws://";
    base.erase(0, 7);
  } else {
    error = "unsupported directory URL";
    return false;
  }
  const std::size_t slash = base.find('/');
  if (slash != std::string::npos) base = base.substr(0, slash);

  std::string relay_host = base;
  if (!relay_host.empty() && relay_host.front() == '[') {
    const std::size_t close = relay_host.find(']');
    if (close != std::string::npos) {
      relay_host = relay_host.substr(1, close - 1);
    }
  } else {
    const std::size_t colon = relay_host.rfind(':');
    if (colon != std::string::npos) relay_host = relay_host.substr(0, colon);
  }
  std::string resolved_host;
  const bool resolved = !relay_host.empty() &&
                        resolve_relay_host(relay_host, resolved_host);

  out = relay_info{};
  out.url = scheme + base + "/v1/relay?connect_id=" +
            url_encode(connect_id) + "&token=" + url_encode(relay_token);
  out.ca_path = auth_ ? effective_server_ca(auth_->settings()) : std::string();
  if (out.ca_path.empty()) {
    // No configured CA: pin the certificate the directory advertises with the
    // relay credentials. The data channel then verifies that exact cert.
    const std::string cert = response.value("tls_cert", std::string());
    if (!cert.empty()) {
      pinned_certificate pin = pin_certificate(cert, std::string());
      if (pin.ok()) out.ca_path = pin.ca_path;
    }
  }
  out.connect_id = connect_id;
  out.token = relay_token;
  out.tls_cert = response.value("tls_cert", std::string());
  if (response.contains("relay") && response["relay"].is_object()) {
    const json& relay = response["relay"];
    if (relay.contains("endpoints") && relay["endpoints"].is_array()) {
      for (const json& item : relay["endpoints"]) {
        if (!item.is_object()) continue;
        relay_endpoint endpoint;
        endpoint.protocol = item.value("protocol", std::string());
        endpoint.port = item.value("port", 0);
        endpoint.secure = item.value("secure", true);
        if (endpoint.protocol == "tcp" || endpoint.protocol == "quic" ||
            endpoint.protocol == "udp" || endpoint.protocol == "http3" ||
            endpoint.protocol == "http2") {
          if (endpoint.port <= 0 || endpoint.port > 65535 || !resolved) {
            continue;
          }
          endpoint.host = resolved_host;
        } else if (endpoint.protocol == "websocket") {
          endpoint.host = relay_host;
        } else {
          continue;
        }
        out.endpoints.push_back(std::move(endpoint));
      }
    }
  }
  return true;
}

bool server_client::post(const std::string& base_url, const std::string& path,
                         const std::string& query, const std::string& payload,
                         std::string& body, int& http_status,
                         std::string& error) {
  return request(true, base_url, path, query, payload, body, http_status,
                 error);
}

bool server_client::get(const std::string& base_url, const std::string& path,
                        const std::string& query, std::string& body,
                        int& http_status, std::string& error) {
  return request(false, base_url, path, query, "", body, http_status, error);
}

bool server_client::request(bool post_method, const std::string& base_url,
                            const std::string& path, const std::string& query,
                            const std::string& payload, std::string& body,
                            int& http_status, std::string& error,
                            directory_http_result* detailed) {
  std::lock_guard<std::mutex> http_lock(http_mutex_);
  directory_http_request outgoing;
  outgoing.post = post_method;
  outgoing.url = base_url;
  outgoing.path = path;
  outgoing.query = query;
  outgoing.payload = payload;
  outgoing.timeout_ms = kHttpTimeoutMs;
  // The transport only loads this for https URLs. Handing it over
  // unconditionally keeps the "is the URL TLS?" question in one place.
  outgoing.ca_path =
      auth_ ? effective_server_ca(auth_->settings()) : std::string();
  // Off by default; when the user turned it on, the directory's certificate
  // (self-signed or private-CA) is accepted without a trust-store check.
  outgoing.insecure_tls =
      auth_ ? auth_->settings().server_insecure_tls : false;
  directory_http_result result;
  const bool ok = directory_http_execute(outgoing, result, error);
  if (detailed != nullptr) *detailed = result;
  if (!ok) {
    body.clear();
    http_status = 0;
    return false;
  }
  body = std::move(result.body);
  http_status = result.status;
  return true;
}

namespace {

/// The local IPv4 address the OS uses to reach the directory. Advertising this
/// one (rather than the first interface address) matters on multi-homed hosts:
/// the connector and the directory are on the same network.
std::string directory_address(const std::string& url) {
  std::string rest = url;
  const std::size_t scheme = rest.find("://");
  if (scheme != std::string::npos) rest = rest.substr(scheme + 3);
  const std::size_t slash = rest.find('/');
  if (slash != std::string::npos) rest = rest.substr(0, slash);
  if (rest.empty()) return std::string();

  std::string host = rest;
  std::string port = "443";
  if (rest.front() == '[') {
    const std::size_t close = rest.find(']');
    if (close == std::string::npos) return std::string();
    host = rest.substr(1, close - 1);
    if (close + 2 <= rest.size() && rest[close + 1] == ':') {
      port = rest.substr(close + 2);
    }
  } else {
    const std::size_t colon = rest.rfind(':');
    if (colon != std::string::npos) {
      host = rest.substr(0, colon);
      port = rest.substr(colon + 1);
    }
  }

  // The directory may be dual-stack or IPv6-only; ask for whatever the name
  // resolves to and let the socket family follow the answer.
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_DGRAM;
  addrinfo* resolved = nullptr;
  if (getaddrinfo(host.c_str(), port.c_str(), &hints, &resolved) != 0) {
    return std::string();
  }

  std::string result;
#if defined(_WIN32)
  SOCKET socket_handle =
      ::socket(resolved->ai_family, SOCK_DGRAM, resolved->ai_protocol);
  if (socket_handle != INVALID_SOCKET) {
    if (::connect(socket_handle,
                  static_cast<const sockaddr*>(resolved->ai_addr),
                  static_cast<int>(resolved->ai_addrlen)) == 0) {
      sockaddr_storage local{};
      int length = sizeof(local);
      if (::getsockname(socket_handle, reinterpret_cast<sockaddr*>(&local),
                        &length) == 0) {
        char text[INET6_ADDRSTRLEN] = {};
        if (local.ss_family == AF_INET) {
          const auto* v4 = reinterpret_cast<const sockaddr_in*>(&local);
          if (inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text)) != nullptr) {
            result = text;
          }
        } else if (local.ss_family == AF_INET6) {
          const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&local);
          if (inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text)) !=
              nullptr) {
            result = text;
          }
        }
      }
    }
    ::closesocket(socket_handle);
  }
#else
  const int socket_handle =
      ::socket(resolved->ai_family, SOCK_DGRAM, resolved->ai_protocol);
  if (socket_handle >= 0) {
    if (::connect(socket_handle, resolved->ai_addr, resolved->ai_addrlen) == 0) {
      sockaddr_storage local{};
      socklen_t length = sizeof(local);
      if (::getsockname(socket_handle, reinterpret_cast<sockaddr*>(&local),
                        &length) == 0) {
        char text[INET6_ADDRSTRLEN] = {};
        if (local.ss_family == AF_INET) {
          const auto* v4 = reinterpret_cast<const sockaddr_in*>(&local);
          if (inet_ntop(AF_INET, &v4->sin_addr, text, sizeof(text)) != nullptr) {
            result = text;
          }
        } else if (local.ss_family == AF_INET6) {
          const auto* v6 = reinterpret_cast<const sockaddr_in6*>(&local);
          if (inet_ntop(AF_INET6, &v6->sin6_addr, text, sizeof(text)) !=
              nullptr) {
            result = text;
          }
        }
      }
    }
    ::close(socket_handle);
  }
#endif
  freeaddrinfo(resolved);

  if (!result.empty() && !is_loopback_peer(result)) return result;
  for (const std::string& address : platform::local_ipv4_addresses()) {
    if (!is_loopback_peer(address)) return address;
  }
  return std::string();
}

}  // namespace

bool server_client::try_register(const std::string& url,
                                 const std::string& invite) {
  const int port = bound_port_ ? bound_port_->load() : 0;
  if (port <= 0) {
    set_state(false, false, "the core is not listening yet");
    return false;
  }
  const app_settings settings = auth_->settings();
  const std::string name =
      settings.device_name.empty() ? std::string("moLink") : settings.device_name;
  const std::string local_address = directory_address(url);
  std::string query = "name=" + url_encode(name) +
                      "&port=" + std::to_string(port) +
                      "&version=" + url_encode(version_);
  if (!local_address.empty()) {
    query += "&address=" + url_encode(local_address);
  }
  if (!invite.empty()) query += "&invite=" + url_encode(invite);

  json payload;
  payload["name"] = name;
  payload["port"] = port;
  if (quic_port_ > 0) payload["quic_port"] = quic_port_;
  if (tcp_port_ > 0) payload["tcp_port"] = tcp_port_;
  if (!tls_fingerprint_.empty()) payload["tls_fingerprint"] = tls_fingerprint_;
  if (!tls_cert_pem_.empty()) payload["tls_cert"] = tls_cert_pem_;
  payload["version"] = version_;
  payload["platform"] = device_platform();
  if (!local_address.empty()) payload["address"] = local_address;
  if (!settings.avatar.empty()) payload["avatar"] = settings.avatar;
  if (!invite.empty()) payload["invite"] = invite;

  const auto record_failure = [this](const id_register_attempt& attempt) {
    diagnostics_.fail(attempt);
    apply_register_diagnostics(false, false);
  };

  std::string body;
  std::string error;
  int http_status = 0;
  directory_http_result detailed;
  if (!request(true, url, "/v1/devices/register", query, payload.dump(), body,
               http_status, error, &detailed)) {
    id_register_attempt attempt;
    attempt.transport_ok = false;
    attempt.transport_error = error;
    record_failure(attempt);
    return false;
  }
  if (http_status != 200) {
    id_register_attempt attempt;
    attempt.transport_ok = true;
    attempt.status = http_status;
    attempt.body_code = detailed.body_code;
    attempt.retry_after = detailed.retry_after;
    record_failure(attempt);
    return false;
  }
  std::string id;
  std::string token;
  std::string display;
  std::string domain;
  try {
    const json response = json::parse(body);
    id = response.value("device_id", std::string());
    token = response.value("token", std::string());
    display = response.value("display_id", std::string());
    domain = response.value("domain", std::string());
  } catch (...) {
    id_register_attempt attempt;
    attempt.transport_ok = true;
    attempt.status = http_status;
    attempt.body_code = "invalid_response";
    record_failure(attempt);
    return false;
  }
  if (id.empty() || token.empty()) {
    id_register_attempt attempt;
    attempt.transport_ok = true;
    attempt.status = http_status;
    attempt.body_code = "missing_token";
    record_failure(attempt);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    token_ = token;
    status_.device_id = id;
    status_.display_id = display;
    status_.url = url;
    status_.domain = domain;
    status_.domain_valid = !domain.empty();
  }
  active_url_ = url;
  save_credentials(url);
  diagnostics_.succeed(id, http_status);
  apply_register_diagnostics(true, true);
  std::fprintf(stderr, "molink-server: registered as %s\n", id.c_str());
  return true;
}

bool server_client::try_heartbeat() {
  const int port = bound_port_ ? bound_port_->load() : 0;
  std::string id;
  std::string token;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = status_.device_id;
    token = token_;
  }
  if (id.empty() || token.empty() || port <= 0) {
    clear_credentials();
    return false;
  }
  const app_settings settings = auth_->settings();
  const std::string name =
      settings.device_name.empty() ? std::string("moLink") : settings.device_name;
  const std::string local_address = directory_address(active_url_);
  std::string query =
      "id=" + url_encode(id) + "&token=" + url_encode(token) +
      "&port=" + std::to_string(port) + "&version=" + url_encode(version_) +
      "&name=" + url_encode(name);
  if (!local_address.empty()) {
    query += "&address=" + url_encode(local_address);
  }
  json payload;
  payload["id"] = id;
  payload["token"] = token;
  payload["port"] = port;
  if (quic_port_ > 0) payload["quic_port"] = quic_port_;
  if (tcp_port_ > 0) payload["tcp_port"] = tcp_port_;
  if (!tls_fingerprint_.empty()) payload["tls_fingerprint"] = tls_fingerprint_;
  if (!tls_cert_pem_.empty()) payload["tls_cert"] = tls_cert_pem_;
  payload["version"] = version_;
  payload["name"] = name;
  payload["platform"] = device_platform();
  if (!local_address.empty()) payload["address"] = local_address;
  if (!settings.avatar.empty()) payload["avatar"] = settings.avatar;
  std::string body;
  std::string error;
  int http_status = 0;
  if (!post(active_url_, "/v1/devices/heartbeat", query, payload.dump(), body,
            http_status, error)) {
    set_state(true, false, error);
    return false;
  }
  if (http_status == 200) {
    // Newer directories return the domain in every heartbeat; a revoked code
    // shows up here immediately instead of waiting for a re-registration.
    try {
      const json response = json::parse(body);
      const std::string domain = response.value("domain", std::string());
      const bool valid = response.value("domain_valid", false);
      bool changed = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = status_.domain != domain ||
                  status_.domain_valid != (valid && !domain.empty());
        status_.domain = domain;
        status_.domain_valid = valid && !domain.empty();
      }
      if (changed) save_credentials(active_url_);
    } catch (...) {
      // An empty body is a valid answer from older directories.
    }
    set_state(true, true, "");
    return true;
  }
  if (http_status == 204) {
    set_state(true, true, "");
    return true;
  }
  if (http_status == 401 || http_status == 404) {
    clear_credentials();
    set_state(false, false,
              "the server does not know this device; registering again");
    return false;
  }
  if (http_status == 409) {
    // The directory only lets one address refresh a device id at a time. A
    // copied configuration therefore waits here until the original address
    // stops heartbeating; it does not silently fight over the record.
    set_state(true, false,
              "this id is online from another device; retrying");
    return false;
  }
  set_state(true, false,
            "server returned HTTP " + std::to_string(http_status));
  return false;
}

void server_client::run() {
  while (running_.load()) {
    const app_settings settings = auth_ ? auth_->settings() : app_settings{};
    const std::string custom_url = trim(settings.server_url);
    const std::string url = effective_server_url(settings);
    const std::string invite = trim(settings.server_invite);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      status_.url = url;
      status_.custom_url = custom_url;
      status_.default_url = default_server_url();
      status_.using_default = settings.server_enabled && custom_url.empty();
      status_.enabled = settings.server_enabled;
    }
    if (url.empty()) {
      active_url_.clear();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        if (status_.registered) {
          status_.registered = false;
          status_.online = false;
          status_.device_id.clear();
          status_.display_id.clear();
          status_.domain.clear();
          status_.domain_valid = false;
          token_.clear();
        }
        status_.last_error.clear();
        status_.last_error_at.clear();
        status_.consecutive_failures = 0;
      }
      diagnostics_.reset();
      for (int i = 0; i < 5 && running_.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
      }
      continue;
    }
    if (url != active_url_) {
      clear_credentials();
      diagnostics_.reset();
      {
        std::lock_guard<std::mutex> lock(mutex_);
        status_.last_error.clear();
        status_.last_error_at.clear();
        status_.consecutive_failures = 0;
      }
      active_url_ = url;
      failures_ = 0;
      last_attempt_ms_ = 0;
      load_credentials(url);
    }

    bool registered = false;
    uint64_t last_heartbeat = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      registered = status_.registered;
      last_heartbeat = status_.last_heartbeat_ms;
    }
    const uint64_t now = epoch_ms();
    if (!registered) {
      const uint64_t backoff = failures_ == 0
                                   ? 2000
                                   : (failures_ < 3 ? 5000 : 30000);
      if (now - last_attempt_ms_ >= backoff) {
        last_attempt_ms_ = now;
        if (try_register(url, invite)) {
          failures_ = 0;
        } else {
          ++failures_;
        }
      }
    } else if (now - last_heartbeat >= kHeartbeatMs &&
               now - last_attempt_ms_ >= 5000) {
      last_attempt_ms_ = now;
      if (try_heartbeat()) failures_ = 0;
    }
    if (reconfigure_.exchange(false)) {
      last_attempt_ms_ = 0;
      failures_ = 0;
    }
    for (int i = 0; i < 5 && running_.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
  }
}

}  // namespace molink
