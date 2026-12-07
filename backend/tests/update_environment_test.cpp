// The updater's install-shape detection: which platform the core runs on, how
// it was installed (AppImage, deb, rpm, Windows setup or portable) and whether
// a native shell started it. The answers used to be #if blocks inside
// update_service.cpp, which meant the Windows and macOS branches were compiled
// but never asserted on the Linux and Windows CI hosts that build them.
//
// probe_update_environment() takes the OS as a parameter and every OS call as a
// probe, so this test answers the Windows and macOS questions with made-up
// facts and asserts the classification; classify_update_environment() then runs
// with no OS calls at all. The native wrapper is checked separately on whatever
// host this runs on.
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "platform/update_environment.h"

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

void expect_eq(const std::string& actual, const std::string& wanted,
               const char* description) {
  ++checks;
  if (actual == wanted) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s (got \"%s\", wanted \"%s\")\n", description,
               actual.c_str(), wanted.c_str());
}

/// Stands in for another host: every question is answered from a table.
struct fake_host {
  std::map<std::string, std::string> env;
  std::string parent_name;
  std::set<std::string> successful_commands;
  std::set<std::string> existing_paths;
  std::set<std::string> writable_directories;
  int command_calls = 0;

  platform::update_environment_probes probes() {
    platform::update_environment_probes p;
    p.env_value = [this](const char* name) {
      const auto it = env.find(name == nullptr ? std::string() : name);
      return it == env.end() ? std::string() : it->second;
    };
    p.parent_process_name = [this](long) { return parent_name; };
    p.command_matches = [this](const std::string& command) {
      ++command_calls;
      return successful_commands.count(command) != 0;
    };
    p.path_exists = [this](const std::string& path) {
      return existing_paths.count(path) != 0;
    };
    p.directory_writable = [this](const std::string& path) {
      return writable_directories.count(path) != 0;
    };
    return p;
  }

  platform::update_environment_inputs gather(update::platform_kind os,
                                             const std::string& arch,
                                             const std::string& core_path) {
    return platform::probe_update_environment(probes(), os, arch, 4242,
                                              core_path);
  }
};

update::runtime_environment classify(update::platform_kind os,
                                     const std::string& arch,
                                     const std::string& dir,
                                     bool marker, bool writable,
                                     const std::string& variant,
                                     const std::string& parent) {
  platform::update_environment_inputs inputs;
  inputs.os = os;
  inputs.arch = arch;
  inputs.executable_directory = dir;
  inputs.portable_marker = marker;
  inputs.executable_directory_writable = writable;
  inputs.shell_variant = variant;
  inputs.parent_process_name = parent;
  if (os == update::platform_kind::windows_os) {
    inputs.program_files = "C:\\Program Files";
    inputs.program_files_x86 = "C:\\Program Files (x86)";
  }
  return platform::classify_update_environment(inputs);
}

}  // namespace

int main() {
  const std::string program_files = "C:\\Program Files";
  const std::string program_files_x86 = "C:\\Program Files (x86)";

  // --- Windows, installed through the setup ---------------------------------
  {
    update::runtime_environment env = classify(
        update::platform_kind::windows_os, "x64",
        "C:\\Program Files\\moLink", false, true, "", "explorer.exe");
    expect(env.platform == update::platform_kind::windows_os,
           "windows: platform is windows_os");
    expect_eq(env.arch, "x64", "windows: arch is carried through");
    expect(!env.windows_portable,
           "windows: an installed build stays non-portable even when the probe "
           "answers writable");
    expect(!env.windows_native_shell, "windows: explorer parent is not native");
    expect(!env.macos && !env.android && !env.appimage && !env.deb && !env.rpm,
           "windows: no other install shape leaks in");
  }

  // --- Windows, portable marker next to the executable ---------------------
  {
    update::runtime_environment env =
        classify(update::platform_kind::windows_os, "x64",
                 "C:\\Program Files\\moLink", true, false, "", "");
    expect(env.windows_portable,
           "windows: the portable marker wins inside Program Files");
  }

  // --- Windows, portable because the folder is writable --------------------
  {
    update::runtime_environment env = classify(
        update::platform_kind::windows_os, "x86", "D:\\apps\\moLink", false,
        true, "", "");
    expect(env.windows_portable,
           "windows: a writable folder outside Program Files is portable");
    expect_eq(env.arch, "x86", "windows: x86 arch survives classification");

    update::runtime_environment readonly = classify(
        update::platform_kind::windows_os, "x64", "D:\\apps\\moLink", false,
        false, "", "");
    expect(!readonly.windows_portable,
           "windows: a read-only folder outside Program Files is not portable");
  }

  // --- Windows, the native shell -------------------------------------------
  {
    expect(classify(update::platform_kind::windows_os, "x64", "D:\\a", false,
                    false, "native", "")
               .windows_native_shell,
           "windows: MOLINK_SHELL_VARIANT=native marks the native shell");
    expect(classify(update::platform_kind::windows_os, "x64", "D:\\a", false,
                    false, "", "molink-native.exe")
               .windows_native_shell,
           "windows: a native parent process name marks the native shell");
    expect(!classify(update::platform_kind::windows_os, "x64", "D:\\a", false,
                     false, "browser", "chrome.exe")
                .windows_native_shell,
           "windows: a browser parent stays non-native");
  }

  // --- Probe asks Windows the right questions ------------------------------
  {
    fake_host host;
    host.env["MOLINK_SHELL_VARIANT"] = "Native";
    host.env["ProgramFiles"] = program_files;
    host.env["ProgramFiles(x86)"] = program_files_x86;
    host.parent_name = "SomeNative.exe";
    host.existing_paths.insert("C:\\apps\\moLink\\portable");
    host.writable_directories.insert("C:\\apps\\moLink");
    const platform::update_environment_inputs inputs = host.gather(
        update::platform_kind::windows_os, "x64",
        "C:\\apps\\moLink\\molink-core.exe");
    expect_eq(inputs.shell_variant, "native",
              "probe: shell variant is lower-cased");
    expect_eq(inputs.parent_process_name, "somenative.exe",
              "probe: parent name is lower-cased");
    expect_eq(inputs.executable_directory, "C:\\apps\\moLink",
              "probe: executable directory is split off the core path");
    expect(inputs.portable_marker, "probe: windows asks for the portable marker");
    expect(inputs.executable_directory_writable,
           "probe: windows asks whether the folder is writable");
    expect_eq(inputs.program_files, program_files,
              "probe: windows reads ProgramFiles");
    expect_eq(inputs.program_files_x86, program_files_x86,
              "probe: windows reads ProgramFiles(x86)");
    expect(host.command_calls == 0,
           "probe: windows never runs the package-database commands");
    expect(inputs.appimage.empty(), "probe: windows does not read APPIMAGE");
  }

  // --- macOS ----------------------------------------------------------------
  {
    update::runtime_environment env = classify(
        update::platform_kind::macos_os, "arm64", "/Applications/moLink.app", true,
        true, "native", "Finder");
    expect(env.platform == update::platform_kind::macos_os,
           "macos: platform is macos_os");
    expect(env.macos, "macos: macos flag is set");
    expect_eq(env.arch, "arm64", "macos: arm64 arch survives");
    expect(!env.windows_portable,
           "macos: windows-only flags stay false on macOS");
  }

  // --- Android --------------------------------------------------------------
  {
    update::runtime_environment env = classify(
        update::platform_kind::android_os, "x64", "/data/local/tmp", true, true,
        "native", "");
    expect(env.android, "android: android flag is set");
    expect_eq(env.arch, "arm64", "android: arch is pinned to arm64");
    expect(!env.windows_portable && !env.deb && !env.rpm,
           "android: no desktop install shape leaks in");
  }

  // --- Linux, AppImage ------------------------------------------------------
  {
    fake_host host;
    host.env["APPIMAGE"] = "/home/z/apps/moLink.AppImage";
    const platform::update_environment_inputs inputs = host.gather(
        update::platform_kind::linux_os, "x64",
        "/tmp/.mount_moLink/moLink/moLink");
    const update::runtime_environment env =
        platform::classify_update_environment(inputs);
    expect(env.platform == update::platform_kind::linux_os,
           "linux: platform is linux_os");
    expect(env.appimage, "linux: APPIMAGE marks the AppImage build");
    expect(!env.deb && !env.rpm,
           "linux: an AppImage is neither deb nor rpm");
    expect(host.command_calls == 0,
           "linux: a mounted AppImage path is not asked of the package "
           "database");
  }

  // --- Linux, deb from the package database --------------------------------
  {
    fake_host host;
    host.successful_commands.insert(
        "dpkg -S '/usr/bin/molink-core' 2>/dev/null");
    const platform::update_environment_inputs inputs =
        host.gather(update::platform_kind::linux_os, "x64",
                    "/usr/bin/molink-core");
    const update::runtime_environment env =
        platform::classify_update_environment(inputs);
    expect(env.deb, "linux: dpkg -S ownership is a deb install");
    expect(!env.rpm, "linux: dpkg ownership does not also claim rpm");
    expect(!env.appimage, "linux: no APPIMAGE means not an AppImage");
  }

  // --- Linux, rpm when dpkg does not know the path -------------------------
  {
    fake_host host;
    host.successful_commands.insert(
        "rpm -qf '/opt/molink/molink-core' 2>/dev/null");
    const platform::update_environment_inputs inputs = host.gather(
        update::platform_kind::linux_os, "x64", "/opt/molink/molink-core");
    const update::runtime_environment env =
        platform::classify_update_environment(inputs);
    expect(env.rpm, "linux: rpm -qf ownership is an rpm install");
    expect(!env.deb, "linux: an rpm-owned path is not a deb");
    expect(host.command_calls == 2,
           "linux: rpm is only asked after dpkg declines");
  }

  // --- Linux, distro fallback when the database does not know the binary ---
  {
    fake_host host;
    host.existing_paths.insert("/etc/debian_version");
    platform::update_environment_inputs inputs = host.gather(
        update::platform_kind::linux_os, "x64", "/usr/local/bin/molink-core");
    expect(inputs.debian_release,
           "probe: the distro marker is read when the path is not packaged");
    update::runtime_environment env = platform::classify_update_environment(inputs);
    expect(env.deb, "linux: the Debian marker is the deb fallback");

    host.existing_paths.clear();
    host.existing_paths.insert("/etc/fedora-release");
    inputs = host.gather(update::platform_kind::linux_os, "x64",
                         "/usr/bin/molink-core");
    env = platform::classify_update_environment(inputs);
    expect(env.rpm, "linux: the Fedora marker is the rpm fallback");
  }

  // --- Linux, a dev build under /tmp is not a package ---------------------
  {
    fake_host host;
    // Even if the package database would claim this path, it must not be
    // asked: an unpacked build is neither a deb nor an rpm.
    host.successful_commands.insert(
        "dpkg -S '/tmp/build/molink-core' 2>/dev/null");
    host.existing_paths.insert("/etc/debian_version");
    const platform::update_environment_inputs inputs = host.gather(
        update::platform_kind::linux_os, "x64", "/tmp/build/molink-core");
    expect(host.command_calls == 0,
           "linux: an unpacked path never reaches the package database");
    const update::runtime_environment env =
        platform::classify_update_environment(inputs);
    expect(!env.deb && !env.rpm,
           "linux: an unpacked build is neither deb nor rpm");
  }

  // --- Packaged layout predicate --------------------------------------------
  {
    expect(platform::packaged_layout("/opt/molink/molink-core"),
           "packaged_layout: /opt/molink/ counts");
    expect(platform::packaged_layout("/usr/bin/molink-core"),
           "packaged_layout: /usr/ counts");
    expect(!platform::packaged_layout("/tmp/build/molink-core"),
           "packaged_layout: /tmp does not count");
    expect(!platform::packaged_layout(""),
           "packaged_layout: an empty path does not count");
  }

  // --- Unknown platform leaves every shape off -----------------------------
  {
    update::runtime_environment env = classify(
        update::platform_kind::unknown, "x64", "", false, false, "native",
        "native");
    expect(env.platform == update::platform_kind::unknown,
           "unknown: platform stays unknown");
    expect(!env.windows_portable && !env.macos && !env.android && !env.deb &&
               !env.rpm && !env.appimage,
           "unknown: no install shape is guessed");
  }

  // --- This host answers for itself ---------------------------------------
  {
    const update::runtime_environment env =
        platform::detect_update_environment(0, "/tmp/molink-core");
    const update::platform_kind host = platform::host_platform_kind();
    expect(env.platform == host,
           "native: detect_update_environment reports this host's OS");
    expect_eq(env.arch, platform::host_arch(),
              "native: the arch matches host_arch()");
    expect(!env.deb && !env.rpm,
           "native: a /tmp core is not a package on any host");
    expect(env.windows_portable == false,
           "native: portability is a Windows-only answer");

#if defined(__linux__)
    expect(host == update::platform_kind::linux_os,
           "native: a Linux build reports linux_os");
    expect(platform::host_arch() == "x64" || platform::host_arch() == "x86" ||
               platform::host_arch() == "arm64",
           "native: host_arch is one of x64, x86, arm64");
#endif
  }

  std::printf("update_environment: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
