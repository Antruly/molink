// The service feature has two parts that can be checked without a running
// service manager: the Windows ImagePath staleness rule, and the rules of the
// systemd user unit that carries the Linux login autostart. The unit text is
// compared byte for byte against the deployed format so a refactor cannot
// silently change what the user manager reads.
#include <cstdio>
#include <string>
#include <vector>

#include "platform/service_unit.h"
#include "service_control.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (ok) return;
  ++g_failures;
  std::fprintf(stderr, "FAIL: %s\n", what.c_str());
}

void expect_equal(const std::string& got, const std::string& want,
                  const std::string& what) {
  expect(got == want, what + " (got \"" + got + "\", want \"" + want + "\")");
}

}  // namespace

int main() {
  using molink::service_status_is_stale;
  using molink::platform::escape_unit_value;
  using molink::platform::systemd_failure_reason;
  using molink::platform::systemd_manager_command;
  using molink::platform::systemd_unit_command;
  using molink::platform::systemd_unit_text;
  using molink::platform::systemd_user_unit_path;
  using molink::platform::unit_environment_entry;

  const std::string expected =
      "C:\\ProgramData\\moLink\\service\\molink-service.exe";

  // 1. The registered path matches and the binary is present: healthy.
  expect(!service_status_is_stale(expected, expected, true),
         "matching path + existing binary is not stale");

  // 2. The registered path matches but the binary is gone: stale.
  expect(service_status_is_stale(expected, expected, false),
         "matching path with a missing binary is stale");

  // 3. The registered path names a different binary: stale.
  expect(service_status_is_stale(
             "C:\\ProgramData\\moLink\\service\\old-service.exe", expected,
             true),
         "a different registered path is stale");

  // Registry ImagePath values may be quoted, and Windows paths are
  // case-insensitive: neither should be reported as stale.
  expect(!service_status_is_stale("\"" + expected + "\"", expected, true),
         "surrounding quotes are ignored");
  expect(!service_status_is_stale(
             "c:\\programdata\\molink\\service\\MOLINK-SERVICE.EXE", expected,
             true),
         "path comparison is case-insensitive");

  // No expectation means the platform cannot judge; an empty registration is
  // never healthy.
  expect(!service_status_is_stale("", "", false),
         "an empty expectation is never stale");
  expect(service_status_is_stale("", expected, true),
         "an empty registered path is stale");

  // --- systemd user unit -------------------------------------------------
  // The unit lives under XDG_CONFIG_HOME when it is set, and under
  // ~/.config otherwise.
  expect_equal(systemd_user_unit_path("/home/z/.config", "/home/z"),
               "/home/z/.config/systemd/user/molink.service",
               "XDG_CONFIG_HOME wins");
  expect_equal(systemd_user_unit_path("", "/home/z"),
               "/home/z/.config/systemd/user/molink.service",
               "HOME is the fallback");
  expect_equal(systemd_user_unit_path("", ""), std::string(),
               "no config home, no path");

  // Values go inside double quotes, so `%`, `"` and `\` must be made
  // literal and a newline must not end the directive.
  expect_equal(escape_unit_value("%h/%u"), "%%h/%%u",
               "percent is doubled");
  expect_equal(escape_unit_value("say \"hi\""), "say \\\"hi\\\"",
               "quotes are escaped");
  expect_equal(escape_unit_value("C:\\Program Files"), "C:\\\\Program Files",
               "backslashes are escaped");
  expect_equal(escape_unit_value("a\nb"), "a b", "newline becomes a space");

  const std::vector<unit_environment_entry> environment = {
      {"DISPLAY", ":0"},
      {"WAYLAND_DISPLAY", ""},
      {"XDG_SESSION_TYPE", "x11"},
  };
  const std::string unit = systemd_unit_text("/opt/moLink/moLink", environment);

  // Byte-for-byte: this is the format the previous inline builder wrote.
  const std::string golden =
      "[Unit]\n"
      "Description=moLink desktop\n"
      "After=graphical-session.target\n"
      "PartOf=graphical-session.target\n"
      "\n"
      "[Service]\n"
      "Type=simple\n"
      "Environment=\"DISPLAY=:0\"\n"
      "Environment=\"XDG_SESSION_TYPE=x11\"\n"
      "ExecStart=\"/opt/moLink/moLink\"\n"
      "Restart=no\n"
      "\n"
      "[Install]\n"
      "WantedBy=graphical-session.target\n";
  expect_equal(unit, golden, "unit text matches the deployed format");

  // An empty value must be dropped rather than written as `Environment="X="`:
  // an empty DISPLAY would be handed to every login and break the shell.
  expect(unit.find("WAYLAND_DISPLAY") == std::string::npos,
         "empty environment entries are skipped");
  expect(unit.find("DISPLAY=:0") != std::string::npos,
         "set environment entries are kept");

  // A shell path with a quote keeps the directive parseable.
  const std::string quoted =
      systemd_unit_text("/opt/odd \"name\"/moLink", environment);
  expect(quoted.find("ExecStart=\"/opt/odd \\\"name\\\"/moLink\"") !=
             std::string::npos,
         "ExecStart escapes the shell path");

  // Command shapes: unit verbs carry the unit, manager verbs do not.
  expect(systemd_unit_command("start") ==
             std::vector<std::string>{"systemctl", "--user", "start",
                                      "molink.service"},
         "start command shape");
  expect(systemd_unit_command("restart") ==
             std::vector<std::string>{"systemctl", "--user", "restart",
                                      "molink.service"},
         "restart command shape");
  expect(systemd_manager_command("daemon-reload") ==
             std::vector<std::string>{"systemctl", "--user", "daemon-reload"},
         "manager command shape");

  // Exit status 127 means systemctl itself could not be executed (no systemd
  // in a container), which is a different sentence from a failed verb.
  expect_equal(systemd_failure_reason("start", 0), std::string(),
               "success has no reason");
  expect_equal(systemd_failure_reason("start", 127),
               "systemctl --user is unavailable",
               "127 names a missing systemctl");
  expect_equal(systemd_failure_reason("stop", 1),
               "systemctl --user stop failed", "verb failure names the verb");

  if (g_failures != 0) {
    std::fprintf(stderr, "%d service_control check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("service_control: %d checks passed\n", g_checks);
  return 0;
}
