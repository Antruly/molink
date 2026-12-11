// Command-line parsing for the transport endpoints. The WebTransport port is
// the one that must be movable: it is the only listener whose certificate a
// browser checks against a hash, and a second moLink product on the same
// machine (or an occupied default) has to be able to hand it another number.
#include <cstdio>
#include <string>
#include <vector>

#include "config.h"
#include "network_settings.h"

namespace {

using namespace molink;

int checks = 0;
int failures = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void expect_eq(int actual, int wanted, const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got %d, wanted %d)\n", description, actual,
               wanted);
}

/// Runs parse_args over a list of arguments (argv[0] is filled in).
bool parse(const std::vector<std::string>& args, core_config& cfg,
           std::string& err) {
  std::vector<std::string> owned;
  owned.push_back("molink-core");
  for (const std::string& arg : args) owned.push_back(arg);
  std::vector<char*> argv;
  for (std::string& arg : owned) argv.push_back(arg.data());
  return parse_args(static_cast<int>(argv.size()), argv.data(), cfg, err);
}

void test_defaults() {
  core_config cfg;
  expect_eq(cfg.webtransport_port, kDefaultWebTransportPort,
            "WebTransport starts on the default port");
  expect(cfg.webtransport_port_explicit == false,
         "the default WebTransport port is not marked explicit");
  expect_eq(cfg.quic_port, kDefaultQuicPort, "QUIC keeps its own default");
}

void test_explicit_port() {
  core_config cfg;
  std::string err;
  expect(parse({"--webtransport-port", "28430"}, cfg, err),
         "an explicit WebTransport port is accepted");
  expect_eq(cfg.webtransport_port, 28430, "the explicit port is stored");
  expect(cfg.webtransport_port_explicit,
         "an explicit port overrides the persisted setting");
}

void test_bad_values() {
  for (const char* bad : {"0", "65536", "-1", "abc", "28430x"}) {
    core_config cfg;
    std::string err;
    const bool ok = parse({"--webtransport-port", bad}, cfg, err);
    expect(!ok, "an out-of-range WebTransport port is rejected");
    expect(err.find("invalid --webtransport-port") != std::string::npos,
           "the rejection names --webtransport-port");
    expect_eq(cfg.webtransport_port, kDefaultWebTransportPort,
              "a rejected value leaves the default in place");
    expect(cfg.webtransport_port_explicit == false,
           "a rejected value does not mark the port explicit");
  }
}

void test_missing_value() {
  core_config cfg;
  std::string err;
  expect(!parse({"--webtransport-port"}, cfg, err),
         "--webtransport-port requires a value");
  expect(err.find("missing value") != std::string::npos,
         "the missing value is reported");
}

void test_other_ports_unaffected() {
  core_config cfg;
  std::string err;
  expect(parse({"--port", "28518", "--quic-port", "28620"}, cfg, err),
         "unrelated port flags still parse");
  expect_eq(cfg.port, 28518, "the web port is stored");
  expect_eq(cfg.quic_port, 28620, "the QUIC port is stored");
  expect_eq(cfg.webtransport_port, kDefaultWebTransportPort,
            "the WebTransport port keeps its default");
}

void test_host_policy() {
  core_config cfg;
  std::string err;
  expect(!parse({"--host", "10.0.0.5"}, cfg, err),
         "a non-loopback host needs --allow-remote");
  core_config allowed;
  std::string err2;
  expect(parse({"--host", "10.0.0.5", "--allow-remote"}, allowed, err2),
         "--allow-remote permits a non-loopback host");
}

}  // namespace

int main() {
  test_defaults();
  test_explicit_port();
  test_bad_values();
  test_missing_value();
  test_other_ports_unaffected();
  test_host_policy();
  std::printf("config: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
