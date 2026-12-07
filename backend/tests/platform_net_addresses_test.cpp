// Which local addresses are worth advertising, and in what order.
//
// The rules are pure, so every case below runs on each CI host without opening
// a socket: this is the part that used to differ between the Windows and POSIX
// branches inside util.cpp. The last two cases walk the real interfaces and
// only assert the invariants (reachable, unique, LAN first), never a fixed
// address, so a build machine with any layout passes.
#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "platform/net_addresses.h"

namespace {

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_list(const std::vector<std::string>& actual,
                 const std::vector<std::string>& wanted,
                 const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::string got;
  for (const std::string& item : actual) got += item + " ";
  std::fprintf(stderr, "FAIL: %s (got \"%s\")\n", description, got.c_str());
}

void test_ipv4_reachable() {
  using molink::platform::ipv4_reachable;
  expect(ipv4_reachable("192.168.2.112"), "a LAN address is reachable");
  expect(ipv4_reachable("10.0.0.5"), "a 10/8 address is reachable");
  expect(ipv4_reachable("172.16.0.1"), "a 172.16/12 address is reachable");
  expect(ipv4_reachable("8.8.8.8"), "a public address is reachable");
  expect(!ipv4_reachable("127.0.0.1"), "loopback is not advertised");
  expect(!ipv4_reachable("127.5.6.7"), "all of 127/8 is loopback");
  expect(!ipv4_reachable("0.0.0.0"), "the unspecified address is not advertised");
  expect(!ipv4_reachable("169.254.10.20"),
         "an APIPA address is not advertised");
  expect(!ipv4_reachable("224.0.0.1"), "multicast is not advertised");
  expect(!ipv4_reachable("255.255.255.255"), "broadcast is not advertised");
  expect(!ipv4_reachable("1.2.3.256"), "an invalid octet does not parse");
  expect(!ipv4_reachable("not-an-ip"), "text does not parse");
  expect(!ipv4_reachable("::1"), "an IPv6 literal is not an IPv4 address");
}

void test_ipv4_private() {
  using molink::platform::ipv4_is_private;
  expect(ipv4_is_private("10.1.2.3"), "10/8 is private");
  expect(ipv4_is_private("172.16.0.1"), "172.16/12 starts at .16");
  expect(ipv4_is_private("172.31.255.1"), "172.16/12 ends at .31");
  expect(!ipv4_is_private("172.15.0.1"), "172.15 is outside the range");
  expect(!ipv4_is_private("172.32.0.1"), "172.32 is outside the range");
  expect(ipv4_is_private("192.168.2.112"), "192.168/16 is private");
  expect(!ipv4_is_private("192.169.1.1"), "192.169 is public");
  expect(!ipv4_is_private("8.8.8.8"), "8.8.8.8 is public");
  expect(!ipv4_is_private("nope"), "unparsable text is not private");
}

void test_ipv6_reachable() {
  using molink::platform::ipv6_reachable;
  expect(ipv6_reachable("240e:370:501:9e21::1"), "a global address is reachable");
  expect(ipv6_reachable("2001:db8::5"), "a documentation address is reachable");
  expect(ipv6_reachable("fd00::1"), "a unique-local address is reachable");
  expect(!ipv6_reachable("::1"), "loopback is not advertised");
  expect(!ipv6_reachable("::"), "the unspecified address is not advertised");
  expect(!ipv6_reachable("fe80::1"), "link-local is not advertised");
  expect(!ipv6_reachable("febf::1"),
         "the whole fe80::/10 range is link-local, not just fe80*");
  expect(!ipv6_reachable("FE80::1"), "the uppercase spelling is link-local too");
  expect(!ipv6_reachable("ff02::1"), "multicast is not advertised");
  expect(!ipv6_reachable("::ffff:192.168.2.10"),
         "an IPv4-mapped address belongs to the IPv4 list only");
  expect(!ipv6_reachable("240e:370::zz::1"), "invalid text does not parse");
  expect(!ipv6_reachable("192.168.2.112"), "an IPv4 literal is not IPv6");
}

void test_append_unique() {
  using molink::platform::append_unique;
  std::vector<std::string> list;
  append_unique(list, "192.168.2.112");
  append_unique(list, "10.0.0.5");
  append_unique(list, "192.168.2.112");
  append_unique(list, "");
  expect_list(list, {"192.168.2.112", "10.0.0.5"},
              "duplicates and empty strings are dropped, order kept");
}

void test_sort_private_first() {
  using molink::platform::sort_private_first;
  std::vector<std::string> list = {"8.8.8.8", "192.168.1.2", "1.1.1.1",
                                   "10.0.0.9", "172.20.0.3"};
  sort_private_first(list);
  expect_list(list,
              {"192.168.1.2", "10.0.0.9", "172.20.0.3", "8.8.8.8", "1.1.1.1"},
              "LAN addresses come first and keep their relative order");
  std::vector<std::string> empty;
  sort_private_first(empty);
  expect(empty.empty(), "sorting an empty list is a no-op");
}

void test_real_interfaces() {
  using molink::platform::ipv4_is_private;
  using molink::platform::ipv4_reachable;
  using molink::platform::ipv6_reachable;
  using molink::platform::local_ipv4_addresses;
  using molink::platform::local_ipv6_addresses;

  const std::vector<std::string> v4 = local_ipv4_addresses();
  bool all_reachable = true;
  bool first_public = false;
  for (const std::string& address : v4) {
    if (!ipv4_reachable(address)) all_reachable = false;
    if (!ipv4_is_private(address)) first_public = true;
    // A public address before a private one breaks the LAN-first promise.
    if (first_public && ipv4_is_private(address)) all_reachable = false;
  }
  expect(all_reachable, "every enumerated IPv4 address is reachable and ordered");
  expect(std::set<std::string>(v4.begin(), v4.end()).size() == v4.size(),
         "the IPv4 list has no duplicates");

  const std::vector<std::string> v6 = local_ipv6_addresses();
  bool v6_ok = true;
  for (const std::string& address : v6) {
    if (!ipv6_reachable(address)) v6_ok = false;
  }
  expect(v6_ok, "every enumerated IPv6 address is reachable");
  expect(std::set<std::string>(v6.begin(), v6.end()).size() == v6.size(),
         "the IPv6 list has no duplicates");
}

}  // namespace

int main() {
  test_ipv4_reachable();
  test_ipv4_private();
  test_ipv6_reachable();
  test_append_unique();
  test_sort_private_first();
  test_real_interfaces();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
