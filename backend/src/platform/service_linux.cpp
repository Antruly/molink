// Linux backend of "start moLink at login": a systemd user unit under
// $XDG_CONFIG_HOME/systemd/user. There is no privileged helper here — the
// unit is owned and enabled by the user manager, which is why the status
// reports `autostart` instead of a service the core starts itself. The unit
// text and the command/exit-status rules live in `platform/service_unit.h`
// so they can be asserted without a systemd session.

#if defined(__linux__)

#include "platform/service_backend.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "platform/service_unit.h"

namespace molink::platform {
namespace {

namespace fs = std::filesystem;

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

std::string read_exe(pid_t pid) {
  if (pid <= 0) return std::string();
  const std::string link = "/proc/" + std::to_string(pid) + "/exe";
  char buffer[4096] = {};
  const ssize_t length = ::readlink(link.c_str(), buffer, sizeof(buffer) - 1);
  if (length <= 0) return std::string();
  return std::string(buffer, static_cast<std::size_t>(length));
}

bool executable(const std::string& path) {
  return !path.empty() && ::access(path.c_str(), X_OK) == 0;
}

std::string find_shell() {
  const std::string explicit_path = env_value("MOLINK_SHELL");
  if (executable(explicit_path)) return explicit_path;
  // The core is spawned by the desktop shell, so its parent is the shell.
  const std::string parent = read_exe(::getppid());
  if (executable(parent) && parent.find("molink-core") == std::string::npos) {
    return parent;
  }
  const std::string path = env_value("PATH");
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t end = path.find(':', start);
    const std::string dir =
        path.substr(start, end == std::string::npos ? std::string::npos
                                                    : end - start);
    if (!dir.empty()) {
      const std::string candidate = dir + "/moLink";
      if (executable(candidate)) return candidate;
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  for (const char* candidate : {"/usr/bin/moLink", "/usr/local/bin/moLink",
                                "/opt/molink/bin/moLink"}) {
    if (executable(candidate)) return candidate;
  }
  return std::string();
}

std::string unit_path() {
  return systemd_user_unit_path(env_value("XDG_CONFIG_HOME"),
                                env_value("HOME"));
}

int run_command(const std::vector<std::string>& args) {
  if (args.empty()) return 127;
  const pid_t pid = ::fork();
  if (pid < 0) return 127;
  if (pid == 0) {
    const int null_fd = ::open("/dev/null", O_WRONLY);
    if (null_fd >= 0) {
      ::dup2(null_fd, STDOUT_FILENO);
      ::dup2(null_fd, STDERR_FILENO);
      ::close(null_fd);
    }
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for (const std::string& arg : args) {
      argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    ::execvp(argv[0], argv.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

std::string unit_text(const std::string& shell) {
  std::vector<unit_environment_entry> environment;
  for (const char* name :
       {"DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_SESSION_TYPE",
        "XDG_CURRENT_DESKTOP", "GDK_BACKEND"}) {
    environment.push_back({name, env_value(name)});
  }
  return systemd_unit_text(shell, environment);
}

bool write_unit(const std::string& path, const std::string& text,
                std::string& err) {
  std::error_code ec;
  fs::create_directories(fs::path(path).parent_path(), ec);
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    err = "cannot write " + path;
    return false;
  }
  out << text;
  out.close();
  if (!out) {
    err = "cannot write " + path;
    return false;
  }
  return true;
}

/// Run `systemctl --user <verb> molink.service` and turn its exit status into
/// the message the activity log shows.
bool run_unit_command(const std::string& verb, std::string& err) {
  const std::string path = unit_path();
  if (path.empty() || !fs::exists(path)) {
    err = "service is not installed";
    return false;
  }
  const int status = run_command(systemd_unit_command(verb));
  err = systemd_failure_reason(verb, status);
  return status == 0;
}

}  // namespace

bool running_in_console_session() {
  // Every Linux session that can be captured is the console session; the
  // concept only exists because Windows separates services from desktops.
  return false;
}

service_status_info query_session_service() {
  service_status_info info;
  info.available = true;
  info.platform = "linux";
  info.autostart = true;
  const std::string path = unit_path();
  info.installed = !path.empty() && fs::exists(path);
  info.running = run_command(systemd_unit_command("is-active")) == 0;
  return info;
}

bool start_session_service(std::string& err) {
  return run_unit_command("start", err);
}

bool stop_session_service(std::string& err) {
  return run_unit_command("stop", err);
}

bool restart_session_service(std::string& err) {
  return run_unit_command("restart", err);
}

bool send_secure_attention(std::string& err) {
  // No Linux equivalent: the secure attention sequence is a Windows
  // lock-screen command handled by the LocalSystem helper.
  (void)err;
  return false;
}

bool install_session_service(std::string& err) {
  const std::string path = unit_path();
  if (path.empty()) {
    err = "cannot resolve the user configuration directory";
    return false;
  }
  const std::string shell = find_shell();
  if (shell.empty()) {
    err = "cannot find the moLink desktop shell (set MOLINK_SHELL)";
    return false;
  }
  if (!write_unit(path, unit_text(shell), err)) return false;
  if (run_command(systemd_manager_command("daemon-reload")) != 0) {
    err = "systemctl --user daemon-reload failed";
    return false;
  }
  if (run_command(systemd_unit_command("enable")) != 0) {
    err = "systemctl --user enable failed";
    return false;
  }
  return true;
}

bool uninstall_session_service(std::string& err) {
  const std::string path = unit_path();
  if (path.empty()) {
    err = "cannot resolve the user configuration directory";
    return false;
  }
  // Disable the login autostart but do not stop the current window: the panel
  // asking for this runs inside it, and disabling is what "uninstall" means
  // here. "Stop" remains the explicit way to end a service-managed window.
  run_command(systemd_unit_command("disable"));
  std::error_code ec;
  fs::remove(path, ec);
  if (ec) {
    err = "cannot remove " + path;
    return false;
  }
  run_command(systemd_manager_command("daemon-reload"));
  return true;
}

}  // namespace molink::platform

#endif  // defined(__linux__)
