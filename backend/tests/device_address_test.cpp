// 目录响应里的局域网地址优先：解析、私有地址判定与连接计划。
//
// 纯函数测试（只依赖 nlohmann/json 与 inet_pton），不需要 libuvcpp，也不
// 打开任何 socket。

#include <cstdio>
#include <string>

#include <nlohmann/json.hpp>

#include "net/device_address.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

using molink::directory_device_info;
using molink::has_usable_lan_candidate;
using molink::host_port_text;
using molink::is_lan_address;
using molink::make_device_connect_plan;
using molink::parse_directory_device;

void test_parse_with_address() {
  nlohmann::json response = {
      {"type", "device"},
      {"id", "GHQE8K9SG"},
      {"display_id", "GHQ-E8K-9SG"},
      {"name", "OFFICE-PC"},
      {"online", true},
      {"host", "molink.ssvr.top"},
      {"port", 28030},
      {"address", "192.168.2.110"},
      {"platform", "windows"},
      {"version", "0.12.51"},
  };
  directory_device_info device;
  std::string error;
  expect(parse_directory_device(response, device, error),
         "a response with host/address/port parses");
  expect(error.empty(), "a valid response has no error");
  expect(device.host == "molink.ssvr.top", "the public host is kept");
  expect(device.lan == "192.168.2.110", "the LAN address is parsed");
  expect(device.port == 28030, "the port is parsed");
  expect(device.online, "online is parsed");
  expect(device.id == "GHQE8K9SG", "the id is parsed");
  expect(device.name == "OFFICE-PC", "the name is parsed");
  expect(device.platform == "windows", "the platform is parsed");
}

void test_parse_without_address_is_unchanged() {
  // 旧目录：没有 address，只有 host。
  nlohmann::json host_only = {
      {"id", "ABCDEFGHJ"}, {"host", "203.0.113.7"}, {"port", 28418}};
  directory_device_info device;
  std::string error;
  expect(parse_directory_device(host_only, device, error),
         "a response without address still parses");
  expect(device.lan.empty(), "no address means no LAN address");
  expect(device.host == "203.0.113.7", "the host alone is kept");
  expect(!has_usable_lan_candidate(device),
         "a response without address has no LAN candidate");
  const auto plan = make_device_connect_plan(device);
  expect(plan.lan_host.empty(), "the plan has no LAN hop");
  expect(plan.wan_host == "203.0.113.7", "the plan keeps the public host");
  expect(plan.port == 28418, "the plan keeps the port");

  // 更旧的目录：只有 peer_ip。
  nlohmann::json legacy = {{"peer_ip", "198.51.100.9"}, {"port", 28418}};
  directory_device_info old;
  expect(parse_directory_device(legacy, old, error),
         "peer_ip alone is accepted");
  expect(old.host == "198.51.100.9", "peer_ip becomes the public host");
  expect(old.lan.empty(), "peer_ip is not a LAN address");
}

void test_parse_rejects_unusable() {
  directory_device_info device;
  std::string error;
  expect(!parse_directory_device(nlohmann::json::parse("{}"), device, error),
         "an empty object is rejected");
  expect(!error.empty(), "the rejection explains itself");

  nlohmann::json no_port = {{"host", "203.0.113.7"}};
  expect(!parse_directory_device(no_port, device, error),
         "a missing port is rejected");
  nlohmann::json zero_port = {{"host", "203.0.113.7"}, {"port", 0}};
  expect(!parse_directory_device(zero_port, device, error),
         "port 0 is rejected");
  nlohmann::json high_port = {{"host", "203.0.113.7"}, {"port", 70000}};
  expect(!parse_directory_device(high_port, device, error),
         "an out-of-range port is rejected");

  // address 为空串：等同没有 address。
  nlohmann::json blank = {{"host", "203.0.113.7"},
                          {"port", 28418},
                          {"address", ""}};
  expect(parse_directory_device(blank, device, error),
         "an empty address is not an error");
  expect(device.lan.empty(), "an empty address stays empty");
}

void test_private_addresses() {
  expect(is_lan_address("10.0.0.1"), "10/8 is private");
  expect(is_lan_address("10.255.255.254"), "10.255 is private");
  expect(is_lan_address("172.16.0.1"), "172.16 is private");
  expect(is_lan_address("172.31.255.1"), "172.31 is private");
  expect(!is_lan_address("172.15.255.1"), "172.15 is not private");
  expect(!is_lan_address("172.32.0.1"), "172.32 is not private");
  expect(is_lan_address("192.168.1.20"), "192.168 is private");
  expect(!is_lan_address("192.169.1.20"), "192.169 is not private");
  expect(is_lan_address("169.254.10.1"), "169.254 link-local is private");
  expect(!is_lan_address("169.253.10.1"), "169.253 is not private");
  expect(is_lan_address("127.0.0.1"), "loopback is a usable LAN target");
  expect(!is_lan_address("8.8.8.8"), "a public IPv4 is not private");
  expect(!is_lan_address("0.0.0.0"), "the unspecified address is not private");
  expect(!is_lan_address(""), "an empty address is not private");
  expect(!is_lan_address("office-pc"), "a hostname is not a LAN literal");
}

void test_private_ipv6() {
  expect(is_lan_address("fc00::1"), "fc00::/7 is private");
  expect(is_lan_address("fd12:3456::1"), "fd00::/8 is within fc00::/7");
  expect(!is_lan_address("fe00::1"), "fe00::/9 is not a LAN range");
  expect(is_lan_address("fe80::1"), "fe80::/10 is link-local");
  expect(is_lan_address("febf::1"), "febf:: is the top of fe80::/10");
  expect(!is_lan_address("fec0::1"), "fec0:: is site-local, not fe80::/10");
  expect(is_lan_address("::1"), "IPv6 loopback is usable");
  expect(!is_lan_address("2001:db8::1"), "documentation IPv6 is not private");
  // 方括号与作用域后缀在目录里可能出现。
  expect(is_lan_address("[fe80::1]"), "brackets are ignored");
  expect(is_lan_address("fe80::1%eth0"), "the scope suffix is ignored");
  // IPv4 映射形式走同一套判断。
  expect(is_lan_address("::ffff:192.168.1.5"), "a mapped private IPv4 counts");
  expect(!is_lan_address("::ffff:8.8.8.8"), "a mapped public IPv4 does not");
}

void test_brackets() {
  expect(host_port_text("192.168.1.5", 28418) == "192.168.1.5:28418",
         "IPv4 needs no brackets");
  expect(host_port_text("fe80::1", 28418) == "[fe80::1]:28418",
         "an IPv6 literal gains brackets");
  expect(host_port_text("molink.ssvr.top", 28030) == "molink.ssvr.top:28030",
         "a hostname needs no brackets");
}

void test_connect_plan() {
  directory_device_info device;
  device.host = "molink.ssvr.top";
  device.lan = "192.168.2.110";
  device.port = 28030;
  expect(has_usable_lan_candidate(device),
         "a private LAN address is a candidate");
  const auto plan = make_device_connect_plan(device);
  expect(plan.lan_host == "192.168.2.110", "the LAN hop comes first");
  expect(plan.wan_host == "molink.ssvr.top", "the public host is the fallback");
  expect(plan.port == 28030, "the shared port is kept");

  // 非私有地址不做优先尝试：主机自报了一个公网地址，直连它没有意义。
  directory_device_info public_lan = device;
  public_lan.lan = "203.0.113.7";
  expect(!has_usable_lan_candidate(public_lan),
         "a public address is not a LAN candidate");
  expect(make_device_connect_plan(public_lan).lan_host.empty(),
         "a public address alone does not add a hop");

  // 局域网地址与公网地址相同：不要重复尝试同一个端点。
  directory_device_info same = device;
  same.host = "192.168.2.110";
  expect(!has_usable_lan_candidate(same),
         "the same address twice is not a LAN-first plan");

  // 只有局域网地址（目录没有 advertise_host）：它同时充当公网地址。
  directory_device_info lan_only;
  lan_only.lan = "10.1.2.3";
  lan_only.host = "10.1.2.3";
  lan_only.port = 28418;
  expect(!has_usable_lan_candidate(lan_only),
         "a single address takes the ordinary path");
}

}  // namespace

int main() {
  test_parse_with_address();
  test_parse_without_address_is_unchanged();
  test_parse_rejects_unusable();
  test_private_addresses();
  test_private_ipv6();
  test_brackets();
  test_connect_plan();

  if (failures != 0) {
    std::fprintf(stderr, "%d/%d checks failed\n", failures, checks);
    return 1;
  }
  std::printf("device address: %d checks passed\n", checks);
  return 0;
}
