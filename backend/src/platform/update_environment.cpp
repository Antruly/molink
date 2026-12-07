#include "platform/update_environment.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "platform/child_process.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#endif

namespace molink::platform {
namespace {

namespace fs = std::filesystem;

std::string lower_ascii(std::string value) {
  for (char& c : value) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return value;
}

/// Case-insensitive prefix test. Windows paths, environment values and process
/// names vary in case; a mixed-case Program Files must still count.
bool path_prefix(const std::string& path, const std::string& prefix) {
  if (prefix.empty() || path.size() < prefix.size()) return false;
  return lower_ascii(path.substr(0, prefix.size())) == lower_ascii(prefix);
}

std::string env_value(const char* name) {
  const char* value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

#if !defined(_WIN32)
/// True when @p command exists and exits 0, which is how dpkg -S and rpm -qf
/// report ownership. Output itself is irrelevant: ownership is the exit code.
bool command_matches(const std::string& command) {
  FILE* pipe = ::popen(command.c_str(), "r");
  if (pipe == nullptr) return false;
  char buffer[256];
  bool saw_output = false;
  while (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    saw_output = true;
  }
  const int status = ::pclose(pipe);
  return saw_output && status != -1 && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0;
}
#else
/// The package-database question is Linux-only; keeping a Windows spelling
/// would only be dead weight.
bool command_matches(const std::string&) { return false; }
#endif

/// True when a file can be created next to the executable. Probe names carry a
/// timestamp so a stale leftover never makes a read-only directory look
/// writable.
bool directory_writable(const std::string& directory) {
  const fs::path dir(directory);
  std::error_code ec;
  if (dir.empty() || !fs::is_directory(dir, ec)) return false;
  const fs::path probe =
      dir / (".molink-write-" + std::to_string(
                                   static_cast<long long>(
                                       std::chrono::steady_clock::now()
                                           .time_since_epoch()
                                           .count())));
  {
    std::ofstream out(probe, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "x";
  }
  fs::remove(probe, ec);
  return true;
}

bool path_exists(const std::string& path) {
  std::error_code ec;
  return fs::exists(fs::path(path), ec);
}

/// Directory part of @p path, splitting on both separators. std::filesystem
/// only knows the host's separator, and a Windows core can be started with
/// either; splitting here keeps the probe answer the same on every host.
std::string directory_of(const std::string& path) {
  const std::size_t cut = path.find_last_of("/\\");
  if (cut == std::string::npos) return std::string();
  return path.substr(0, cut);
}

/// @p name inside @p dir, using the separator @p dir already uses.
std::string join_path(const std::string& dir, const char* name) {
  if (dir.empty()) return name;
  const char sep = dir.find('\\') != std::string::npos ? '\\' : '/';
  return dir + sep + name;
}

}  // namespace

bool packaged_layout(const std::string& core_path) {
  return core_path.rfind("/opt/molink/", 0) == 0 ||
         core_path.rfind("/usr/", 0) == 0;
}

update::platform_kind host_platform_kind() {
#if defined(_WIN32)
  return update::platform_kind::windows_os;
#elif defined(__APPLE__)
  return update::platform_kind::macos_os;
#elif defined(__ANDROID__)
  return update::platform_kind::android_os;
#else
  return update::platform_kind::linux_os;
#endif
}

std::string host_arch() {
#if defined(_WIN32)
#if defined(_M_ARM64)
  return "arm64";
#elif defined(_M_IX86)
  return "x86";
#else
  return "x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
  return "arm64";
#else
  return "x64";
#endif
#elif defined(__ANDROID__)
  return "arm64";
#else
#if defined(__x86_64__)
  return "x64";
#elif defined(__i386__)
  return "x86";
#elif defined(__aarch64__)
  return "arm64";
#else
  return "x64";
#endif
#endif
}

update_environment_inputs probe_update_environment(
    const update_environment_probes& probes, update::platform_kind os,
    const std::string& arch, long parent_pid, const std::string& core_path) {
  update_environment_inputs inputs;
  inputs.os = os;
  inputs.arch = arch.empty() ? "x64" : arch;
  inputs.core_path = core_path;

  if (os == update::platform_kind::windows_os) {
    inputs.shell_variant = lower_ascii(probes.env_value("MOLINK_SHELL_VARIANT"));
    inputs.parent_process_name =
        lower_ascii(probes.parent_process_name(parent_pid));
    inputs.program_files = probes.env_value("ProgramFiles");
    inputs.program_files_x86 = probes.env_value("ProgramFiles(x86)");
    const std::string dir = directory_of(core_path);
    inputs.executable_directory = dir;
    inputs.portable_marker = probes.path_exists(join_path(dir, "portable"));
    inputs.executable_directory_writable = probes.directory_writable(dir);
  } else if (os == update::platform_kind::linux_os) {
    inputs.appimage = probes.env_value("APPIMAGE");
    if (packaged_layout(core_path)) {
      inputs.package_owns_executable =
          probes.command_matches("dpkg -S '" + core_path + "' 2>/dev/null");
      if (!inputs.package_owns_executable) {
        inputs.package_owner_is_rpm =
            probes.command_matches("rpm -qf '" + core_path + "' 2>/dev/null");
      }
      inputs.debian_release = probes.path_exists("/etc/debian_version");
      inputs.redhat_release = probes.path_exists("/etc/redhat-release") ||
                              probes.path_exists("/etc/fedora-release");
    }
  }
  return inputs;
}

update::runtime_environment classify_update_environment(
    const update_environment_inputs& inputs) {
  update::runtime_environment env;
  env.arch = inputs.arch;
  switch (inputs.os) {
    case update::platform_kind::windows_os: {
      env.platform = update::platform_kind::windows_os;
      // The native shell announces itself either by variable or by the parent
      // process name, depending on who started the core.
      env.windows_native_shell =
          inputs.shell_variant == "native" ||
          inputs.parent_process_name.find("native") != std::string::npos;
      const std::string& dir = inputs.executable_directory;
      const bool under_program_files =
          path_prefix(dir, inputs.program_files) ||
          path_prefix(dir, inputs.program_files_x86);
      env.windows_portable =
          inputs.portable_marker ||
          (!under_program_files && inputs.executable_directory_writable);
      break;
    }
    case update::platform_kind::macos_os:
      env.platform = update::platform_kind::macos_os;
      env.macos = true;
      break;
    case update::platform_kind::android_os:
      env.platform = update::platform_kind::android_os;
      env.android = true;
      env.arch = "arm64";
      break;
    case update::platform_kind::linux_os:
      env.platform = update::platform_kind::linux_os;
      env.appimage = !inputs.appimage.empty();
      if (packaged_layout(inputs.core_path)) {
        // dpkg -S / rpm -qf are the authoritative checks: an unpacked build
        // under /tmp is neither, even on Debian. The distro marker is only a
        // fallback for a core started from a path the package database does
        // not know (for example a copied binary).
        env.deb = inputs.package_owns_executable;
        if (!env.deb) env.rpm = inputs.package_owner_is_rpm;
        if (!env.deb && !env.rpm) {
          if (inputs.debian_release) {
            env.deb = true;
          } else if (inputs.redhat_release) {
            env.rpm = true;
          }
        }
      }
      break;
    case update::platform_kind::unknown:
      break;
  }
  return env;
}

update::runtime_environment detect_update_environment(long parent_pid,
                                                      const std::string& core_path) {
  update_environment_probes probes;
  probes.env_value = env_value;
  probes.parent_process_name = parent_process_name;
  probes.command_matches = command_matches;
  probes.path_exists = path_exists;
  probes.directory_writable = directory_writable;
  return classify_update_environment(probe_update_environment(
      probes, host_platform_kind(), host_arch(), parent_pid, core_path));
}

}  // namespace molink::platform
