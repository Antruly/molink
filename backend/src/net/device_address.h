#pragma once

#include <string>

#include <nlohmann/json.hpp>

namespace molink {

/// 目录（/v1/devices/public、/v1/devices）返回的一台设备。
///
/// `lan` 是主机自报的局域网地址（可能是空串），`host` 是目录给出的公网可达
/// 地址（旧目录只有 `peer_ip`）。两者都是可选的：没有 `address` 时本结构体
/// 的行为与以前的 `host`/`port` 完全一致。
struct directory_device_info {
  std::string id;
  std::string display_id;
  std::string name;
  std::string platform;
  std::string avatar;
  std::string version;
  /// 主机自报的局域网地址，可能为空，也可能不是私有地址。
  std::string lan;
  /// 公网可达地址（`host`，旧目录回退到 `peer_ip`）。
  std::string host;
  int port = 0;
  bool online = false;
};

/// 解析一条设备响应。缺字段时保留空值，不报错；`port` 不在 1..65535 或
/// `host` 为空时返回 false（这样的设备无法连接）。
bool parse_directory_device(const nlohmann::json& response,
                            directory_device_info& out, std::string& error);

/// 该地址是否值得优先尝试：10/8、172.16/12、192.168/16、169.254/16、
/// 127/8（目录请求来自回环时返回主机自报的回环地址）、
/// IPv6 fc00::/7、fe80::/10、::1，以及 IPv4 映射形式。
///
/// 只接受数字地址；方括号、`%scope` 后缀和首尾空白会被忽略。主机名返回
/// false：它可能是公网域名，无法离线判断，交给常规路径。
bool is_lan_address(const std::string& address);

/// 是否应该先试局域网地址再走公网地址。要求 `lan` 非空、是局域网地址且
/// 端口有效、`host` 也有效（两个都试过才报错）。
bool has_usable_lan_candidate(const directory_device_info& device);

/// `host:port` 文本，IPv6 字面量加方括号。
std::string host_port_text(const std::string& host, int port);

/// 一次连接尝试的两个可选目标：先 `lan_host`（可为空），失败后
/// `wan_host`。`port` 是两者共用的端口。
struct device_connect_plan {
  std::string lan_host;
  std::string wan_host;
  int port = 0;
};

/// 由目录响应得到连接计划。没有局域网地址时 `lan_host` 为空，调用方应完全
/// 走原有路径。
device_connect_plan make_device_connect_plan(const directory_device_info& device);

}  // namespace molink
