#pragma once

#include <functional>
#include <string>

#include "update_logic.h"

/// Which OS this process runs on, which or how it was installed. Every question
/// here used to be an `#if` block inside update_service.cpp, so the Windows and
/// macOS answers could only ever be compiled, never asserted, on the host that
/// builds them.
///
/// The questions are now split in two: the probes are the OS calls (environment,
/// process name, package database, filesystem), the classification is the
/// updater's rules over the answers. Only the probes carry `#if`; the rules do
/// not, so a Linux build runs the Windows and macOS classification with made-up
/// facts and fails a test instead of rotting silently.
namespace molink::platform {

/// Raw answers about this installation. One field per question, no rules.
struct update_environment_inputs {
  update::platform_kind os = update::platform_kind::unknown;
  /// x64, x86 or arm64.
  std::string arch = "x64";
  std::string core_path;
  /// Directory of the executable, already split by the host's own path rules.
  /// Kept separate so a test can describe a Windows install from Linux, where
  /// backslashes are ordinary characters.
  std::string executable_directory;
  /// MOLINK_SHELL_VARIANT, the native shell's own marker.
  std::string shell_variant;
  /// Lower-cased base name of the shell that started this core.
  std::string parent_process_name;
  std::string program_files;
  std::string program_files_x86;
  /// $APPIMAGE when the core runs inside one.
  std::string appimage;
  /// `<core dir>/portable` exists: the portable package writes that marker.
  bool portable_marker = false;
  /// The executable's directory accepts a new file, so an in-place update can
  /// succeed there (an installed build under Program Files cannot).
  bool executable_directory_writable = false;
  /// `dpkg -S` / `rpm -qf` claim the executable when the layout is packaged.
  bool package_owns_executable = false;
  /// The owner in that case is rpm, not dpkg.
  bool package_owner_is_rpm = false;
  /// The distro marker files used only when the package database does not know
  /// a packaged-looking binary (a copied build, for instance).
  bool debian_release = false;
  bool redhat_release = false;
};

/// The OS calls behind those facts. A test substitutes them to answer for
/// another platform; production code passes probes that really ask this host.
struct update_environment_probes {
  std::function<std::string(const char*)> env_value;
  std::function<std::string(long)> parent_process_name;
  std::function<bool(const std::string&)> command_matches;
  std::function<bool(const std::string&)> path_exists;
  std::function<bool(const std::string&)> directory_writable;
};

/// True when @p core_path looks like an installed package (/opt/molink/ or
/// /usr/). A build unpacked under /tmp is neither, even on Debian: the package
/// database only gets asked for a path it could own.
bool packaged_layout(const std::string& core_path);

/// What this binary is, decided at build time.
update::platform_kind host_platform_kind();

/// Architecture of this binary: x64, x86 or arm64.
std::string host_arch();

/// Ask @p probes only the questions @p os needs. @p os is a parameter, not a
/// compile-time constant, so the Windows and macOS question sets run on any
/// host.
update_environment_inputs probe_update_environment(
    const update_environment_probes& probes, update::platform_kind os,
    const std::string& arch, long parent_pid, const std::string& core_path);

/// Turn the answers into the updater's decision. No OS calls, so the rules for
/// a portable Windows build or a deb install can be asserted anywhere.
update::runtime_environment classify_update_environment(
    const update_environment_inputs& inputs);

/// Probe this process with the real OS calls and classify the result. What
/// update_service::detect_environment() exposes to the CLI and the API.
update::runtime_environment detect_update_environment(long parent_pid,
                                                      const std::string& core_path);

}  // namespace molink::platform
