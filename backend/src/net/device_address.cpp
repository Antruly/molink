#include "net/device_address.h"

#include <cstring>
#include <string>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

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

/// 去掉 IPv6 字面量的方括号与 `%eth0` 作用域后缀。目录保存地址时已经这样
/// 处理过，但这里不依赖对端。
std::string bare_address(std::string value) {
  value = trim_copy(value);
  if (value.size() > 2 && value.front() == '[' && value.back() == ']') {
    value = value.substr(1, value.size() - 2);
  }
  const std::size_t scope = value.find('%');
  if (scope != std::string::npos) value.resize(scope);
  return value;
}

bool is_private_v4(const unsigned char bytes[4]) {
  if (bytes[0] == 10) return true;                                  // 10/8
  if (bytes[0] == 172 && bytes[1] >= 16 && bytes[1] <= 31) {        // 172.16/12
    return true;
  }
  if (bytes[0] == 192 && bytes[1] == 168) return true;              // 192.168/16
  if (bytes[0] == 169 && bytes[1] == 254) return true;              // 169.254/16
  if (bytes[0] == 127) return true;                                 // 127/8
  return false;
}

}  // namespace

bool is_lan_address(const std::string& address) {
  const std::string value = bare_address(address);
  if (value.empty()) return false;

  unsigned char v4[4] = {};
  if (::inet_pton(AF_INET, value.c_str(), v4) == 1) {
    return is_private_v4(v4);
  }

  unsigned char v6[16] = {};
  if (::inet_pton(AF_INET6, value.c_str(), v6) != 1) return false;

  // ::1
  static const unsigned char kLoopback[16] = {0, 0, 0, 0, 0, 0, 0, 0,
                                              0, 0, 0, 0, 0, 0, 0, 1};
  if (std::memcmp(v6, kLoopback, sizeof(kLoopback)) == 0) return true;

  // ::ffff:a.b.c.d 与 IPv4 走同一套判断。
  bool mapped = true;
  for (int i = 0; i < 10; ++i) {
    if (v6[i] != 0) {
      mapped = false;
      break;
    }
  }
  if (mapped && v6[10] == 0xff && v6[11] == 0xff) {
    return is_private_v4(v6 + 12);
  }

  // fc00::/7（唯一本地地址）
  if ((v6[0] & 0xfe) == 0xfc) return true;
  // fe80::/10（链路本地）
  if (v6[0] == 0xfe && (v6[1] & 0xc0) == 0x80) return true;
  return false;
}

std::string host_port_text(const std::string& host, int port) {
  std::string text = host;
  // 已经是方括号形式就原样保留；其余含冒号的字面量（IPv6）加方括号。
  if (!(text.size() > 1 && text.front() == '[' && text.back() == ']') &&
      text.find(':') != std::string::npos) {
    text = "[" + text + "]";
  }
  return text + ":" + std::to_string(port);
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
