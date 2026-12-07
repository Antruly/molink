#include "net/device_address.h"

#include <string>

#include "net/endpoint.h"

namespace molink {
namespace {

std::string trim_copy(const std::string& value) {
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t' ||
          value[start] == '\r' || value[start] == '\n')) {
    ++start;
  }
  std::size_t end = value.size();
  while (end > start &&
         (value[end - 1] == ' ' || value[end - 1] == '\t' ||
          value[end - 1] == '\r' || value[end - 1] == '\n')) {
    --end;
  }
  return value.substr(start, end - start);
}

}  // namespace

bool is_lan_address(const std::string& address) {
  // The ranges live in net/endpoint.cpp: RFC 1918, 169.254/16, 127/8, fc00::/7,
  // fe80::/10, ::1, and the IPv4-mapped spelling of each. Brackets and a
  // `%eth0` scope are tolerated because the directory may echo them back.
  return net::is_private_address(address);
}

std::string host_port_text(const std::string& host, int port) {
  // The formatter lives in net/endpoint.cpp so "host:port" has one spelling,
  // IPv6 literals included. An impossible port is left as written so a broken
  // directory entry shows up in the log instead of looking valid.
  if (port <= 0 || port > 65535) return host + ":" + std::to_string(port);
  net::endpoint value;
  value.host = host;
  value.port = static_cast<std::uint16_t>(port);
  return net::format_endpoint(value);
}

bool parse_directory_device(const nlohmann::json& response,
                            directory_device_info& out, std::string& error) {
  error.clear();
  out = directory_device_info{};
  if (!response.is_object()) {
    error = "the directory returned a device that is not an object";
    return false;
  }
  try {
    out.id = response.value("id", std::string());
    out.display_id = response.value("display_id", std::string());
    out.name = response.value("name", std::string());
    out.platform = response.value("platform", std::string());
    out.avatar = response.value("avatar", std::string());
    out.version = response.value("version", std::string());
    out.online = response.value("online", false);
    out.port = response.value("port", 0);
    if (response.contains("host") && response["host"].is_string()) {
      out.host = trim_copy(response["host"].get<std::string>());
    }
    // 旧目录只有 peer_ip；它同样是对外可达地址。
    if (out.host.empty() && response.contains("peer_ip") &&
        response["peer_ip"].is_string()) {
      out.host = trim_copy(response["peer_ip"].get<std::string>());
    }
    // address 是主机自报的局域网地址，只有端口对应的主机上才有效。
    if (response.contains("address") && response["address"].is_string()) {
      out.lan = trim_copy(response["address"].get<std::string>());
    }
    // 只有局域网地址的目录（或 advertise_host 未配置）也要能连：把它当作
    // 公网地址使用，连接计划里不会再重复尝试。
    if (out.host.empty()) out.host = out.lan;
  } catch (...) {
    error = "the directory returned an invalid device";
    return false;
  }
  if (out.host.empty() && out.lan.empty()) {
    error = "the directory returned a device without an address";
    return false;
  }
  if (out.port <= 0 || out.port > 65535) {
    error = "the directory returned a device without a valid port";
    return false;
  }
  return true;
}

bool has_usable_lan_candidate(const directory_device_info& device) {
  if (device.port <= 0 || device.port > 65535) return false;
  if (device.lan.empty() || !is_lan_address(device.lan)) return false;
  // 局域网地址就是公网地址时没有第二条路径可退，交给常规流程即可。
  return !device.host.empty() && device.host != device.lan;
}

device_connect_plan make_device_connect_plan(
    const directory_device_info& device) {
  device_connect_plan plan;
  plan.port = device.port;
  plan.wan_host = device.host;
  if (has_usable_lan_candidate(device)) plan.lan_host = device.lan;
  return plan;
}

}  // namespace molink
