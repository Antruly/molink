#pragma once

// Rules for the systemd user unit that carries the "start moLink at login"
// autostart on Linux. They are pure: the environment, the shell path and the
// command exit status come in as arguments, so the file text and the error
// wording can be asserted on any host instead of only on a running GNOME
// session.

#include <string>
#include <vector>

namespace molink::platform {

/// One `Environment=` directive of the unit.
struct unit_environment_entry {
  std::string name;
  std::string value;
};

/// `$XDG_CONFIG_HOME/systemd/user/molink.service`, or
/// `$HOME/.config/systemd/user/molink.service` when XDG_CONFIG_HOME is unset.
/// Empty when neither variable names a directory.
inline std::string systemd_user_unit_path(const std::string& config_home,
                                          const std::string& home) {
  if (!config_home.empty()) {
    return config_home + "/systemd/user/molink.service";
  }
  if (!home.empty()) return home + "/.config/systemd/user/molink.service";
  return std::string();
}

/// systemd treats `%` as a specifier introducer, `"` and `\` as the quoting
/// pair, and a raw newline would end the directive early. Doubling/prefixing
/// them keeps the value literal; newlines collapse to a space because a
/// display value that contains one names nothing usable anyway.
inline std::string escape_unit_value(const std::string& value) {
  std::string out;
  out.reserve(value.size());
  for (char c : value) {
    if (c == '%') {
      out += "%%";
    } else if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n' || c == '\r') {
      out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  return out;
}

/// The whole unit file. Entries whose value is empty are skipped: writing
/// `Environment="DISPLAY="` would hand an empty display to every login and
/// break the shell the unit is meant to start.
inline std::string systemd_unit_text(
    const std::string& shell,
    const std::vector<unit_environment_entry>& environment) {
  std::string unit =
      "[Unit]\n"
      "Description=moLink desktop\n"
      "After=graphical-session.target\n"
      "PartOf=graphical-session.target\n"
      "\n"
      "[Service]\n"
      "Type=simple\n";
  for (const unit_environment_entry& entry : environment) {
    if (entry.value.empty()) continue;
    unit += "Environment=\"" + entry.name + "=" +
            escape_unit_value(entry.value) + "\"\n";
  }
  unit += "ExecStart=\"" + escape_unit_value(shell) + "\"\n";
  unit +=
      "Restart=no\n"
      "\n"
      "[Install]\n"
      "WantedBy=graphical-session.target\n";
  return unit;
}

/// `systemctl --user <verb> molink.service`
inline std::vector<std::string> systemd_unit_command(const std::string& verb) {
  return {"systemctl", "--user", verb, "molink.service"};
}

/// `systemctl --user <verb>` for verbs that act on the manager, not a unit.
inline std::vector<std::string> systemd_manager_command(
    const std::string& verb) {
  return {"systemctl", "--user", verb};
}

/// Why `systemctl --user <verb>` failed. 127 means the binary could not be
/// executed at all — no systemd in a container, or a PATH without it — which
/// is a different sentence from a command that ran and returned an error.
/// Status 0 yields an empty reason.
inline std::string systemd_failure_reason(const std::string& verb,
                                          int status) {
  if (status == 0) return std::string();
  if (status == 127) return "systemctl --user is unavailable";
  return "systemctl --user " + verb + " failed";
}

}  // namespace molink::platform
