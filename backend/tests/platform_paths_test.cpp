// Per-OS home/cache/clipboard path policy, without touching the real
// environment: every rule takes an explicit family and an env lookup.
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "platform/config_dir.h"
#include "platform/executable.h"
#include "platform/helper_protocol.h"
#include "platform/paths.h"

namespace {

using namespace molink;
using platform::env_lookup;
using platform::os_family;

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

env_lookup env_from(const std::map<std::string, std::string>& vars) {
  return [vars](const char* name) {
    const auto it = vars.find(name);
    return it != vars.end() ? it->second : std::string();
  };
}

void test_windows_local_appdata() {
  const env_lookup env =
      env_from({{"USERPROFILE", "C:\\Users\\Z"},
                {"LOCALAPPDATA", "C:\\Users\\Z\\AppData\\Local"}});
  expect_eq(platform::home_directory(os_family::windows, env),
            "C:\\Users\\Z", "windows: USERPROFILE is the home");
  expect_eq(platform::clipboard_cache_directory(os_family::windows, env),
            "C:\\Users\\Z\\AppData\\Local\\moLink\\cache\\clipboard",
            "windows: staging lives under LOCALAPPDATA");
  expect_eq(platform::clipboard_virtual_directory(os_family::windows, env),
            "C:\\Users\\Z\\AppData\\Local\\moLink\\cache\\clip",
            "windows: the virtual mount sits beside staging");
}

void test_windows_fallbacks() {
  // No LOCALAPPDATA: the documented AppData\Local path under the profile.
  const env_lookup profile_only =
      env_from({{"USERPROFILE", "C:\\Users\\Z"}});
  expect_eq(platform::clipboard_cache_directory(os_family::windows,
                                                profile_only),
            "C:\\Users\\Z\\AppData\\Local\\moLink\\cache\\clipboard",
            "windows: no LOCALAPPDATA falls back to the profile");

  // No USERPROFILE either: %HOMEDRIVE%%HOMEPATH% (service accounts).
  const env_lookup drive_share =
      env_from({{"HOMEDRIVE", "D:"}, {"HOMEPATH", "\\Users\\svc"}});
  expect_eq(platform::home_directory(os_family::windows, drive_share),
            "D:\\Users\\svc", "windows: HOMEDRIVE+HOMEPATH is the home");
  expect_eq(platform::clipboard_cache_directory(os_family::windows,
                                                drive_share),
            "D:\\Users\\svc\\AppData\\Local\\moLink\\cache\\clipboard",
            "windows: drive+share feeds the cache fallback");

  // Nothing at all still yields a usable absolute path.
  const env_lookup empty = env_from({});
  expect_eq(platform::home_directory(os_family::windows, empty), "C:\\",
            "windows: no environment still yields C:\\");
}

void test_macos() {
  const env_lookup env = env_from({{"HOME", "/Users/z"}});
  expect_eq(platform::home_directory(os_family::macos, env), "/Users/z",
            "macos: HOME is the home");
  expect_eq(platform::clipboard_cache_directory(os_family::macos, env),
            "/Users/z/Library/Caches/moLink/clipboard",
            "macos: staging lives under Library/Caches");
  expect_eq(platform::clipboard_virtual_directory(os_family::macos, env),
            "/Users/z/Library/Caches/moLink/clip",
            "macos: the virtual mount sits beside staging");
}

void test_linux() {
  const env_lookup home_only = env_from({{"HOME", "/home/z"}});
  expect_eq(platform::clipboard_cache_directory(os_family::linux_, home_only),
            "/home/z/.cache/molink/clipboard",
            "linux: no XDG_CACHE_HOME falls back to ~/.cache");
  expect_eq(platform::clipboard_virtual_directory(os_family::linux_,
                                                  home_only),
            "/home/z/.cache/molink/clip",
            "linux: the virtual mount sits beside staging");

  const env_lookup xdg =
      env_from({{"HOME", "/home/z"}, {"XDG_CACHE_HOME", "/var/cache/z"}});
  expect_eq(platform::clipboard_cache_directory(os_family::linux_, xdg),
            "/var/cache/z/molink/clipboard",
            "linux: XDG_CACHE_HOME wins over ~/.cache");
  expect_eq(platform::home_directory(os_family::linux_, xdg), "/home/z",
            "linux: HOME is still the home directory");

  const env_lookup empty = env_from({});
  expect_eq(platform::home_directory(os_family::linux_, empty), "/",
            "linux: no HOME still yields an absolute base");
  const std::string fallback =
      platform::clipboard_cache_directory(os_family::linux_, empty);
  expect(!fallback.empty() && fallback.front() == '/',
         "linux: no environment still yields an absolute cache path");
}

void test_echo_path_key() {
  // Windows folds case, so a remote echo of C:\Users\Z\A.TXT matches the local
  // spelling; separators are normalised on every platform.
  expect_eq(platform::echo_path_key(os_family::windows,
                                    "C:\\Users\\Z\\A.TXT"),
            "c:/users/z/a.txt", "windows: echo key folds case and separators");
  expect_eq(platform::echo_path_key(os_family::linux_, "/home/Z/A.TXT"),
            "/home/Z/A.TXT", "linux: echo key keeps case");
  expect_eq(platform::echo_path_key(os_family::macos, "/Users/Z/A.TXT"),
            "/Users/Z/A.TXT", "macos: echo key keeps case");
  expect_eq(platform::echo_path_key(os_family::windows, "C:/Users/Z/A.TXT"),
            "c:/users/z/a.txt",
            "windows: an already-forward-slash path folds the same way");
}

void test_download_root_and_system_roots() {
  // Default storage root: the OS home plus moLink, with the Windows
  // HOMEDRIVE+HOMEPATH fallback and an empty answer when no home is named.
  expect_eq(platform::download_root_directory(
                os_family::windows, env_from({{"USERPROFILE", "C:\\Users\\Z"}})),
            "C:\\Users\\Z\\moLink", "windows: download root under the profile");
  expect_eq(platform::download_root_directory(
                os_family::windows,
                env_from({{"HOMEDRIVE", "D:"}, {"HOMEPATH", "\\Users\\Z"}})),
            "D:\\Users\\Z\\moLink",
            "windows: HOMEDRIVE+HOMEPATH stands in for the profile");
  expect_eq(platform::download_root_directory(os_family::windows, env_from({})),
            std::string(), "windows: no home means no default root");
  expect_eq(platform::download_root_directory(
                os_family::linux_, env_from({{"HOME", "/home/z"}})),
            "/home/z/moLink", "linux: download root under $HOME");
  expect_eq(platform::download_root_directory(
                os_family::macos, env_from({{"HOME", "/Users/z"}})),
            "/Users/z/moLink", "macos: download root under $HOME");
  expect_eq(platform::download_root_directory(os_family::linux_, env_from({})),
            std::string(), "linux: an empty environment has no default root");

  // System roots: Windows trusts the environment first and keeps the literal
  // spellings for a service account whose environment was stripped.
  const std::vector<std::string> windows_roots = platform::system_roots(
      os_family::windows,
      env_from({{"SystemRoot", "D:\\Win"},
                {"ProgramFiles", "D:\\PF"},
                {"ProgramFiles(x86)", "D:\\PF86"},
                {"ProgramData", "D:\\PD"}}));
  expect(windows_roots.size() == 8, "windows: four env roots and four literals");
  expect(windows_roots[0] == "D:\\Win" &&
             windows_roots[1] == "D:\\PF" &&
             windows_roots[2] == "D:\\PF86" &&
             windows_roots[3] == "D:\\PD",
         "windows: the environment names the roots first");
  expect(windows_roots[4] == "C:\\Windows" &&
             windows_roots[5] == "C:\\Program Files" &&
             windows_roots[6] == "C:\\Program Files (x86)" &&
             windows_roots[7] == "C:\\ProgramData",
         "windows: the literal roots survive an empty environment");
  expect(platform::system_roots(os_family::windows, env_from({})).size() == 4,
         "windows: without the environment only the literals remain");

  const std::vector<std::string> posix_roots =
      platform::system_roots(os_family::linux_, env_from({}));
  expect(posix_roots.size() == 18, "linux: the fixed system prefix list");
  expect(posix_roots[0] == "/usr" && posix_roots[1] == "/etc",
         "linux: /usr and /etc come first");
  bool has_macos_roots = false;
  for (const std::string& root : posix_roots) {
    if (root == "/System" || root == "/Library" || root == "/Applications") {
      has_macos_roots = true;
    }
  }
  expect(has_macos_roots, "the POSIX list also covers macOS system folders");
  expect(platform::system_roots(os_family::macos, env_from({})) == posix_roots,
         "macos and linux share the POSIX list");
}

void test_config_directory() {
  // Windows prefers the shell-resolved roaming folder, falls back to %APPDATA%
  // (a service account whose environment was stripped) and never invents a
  // base; macOS and Linux follow their documented per-user locations.
  expect_eq(platform::config_directory(os_family::windows,
                                       "D:\\Profiles\\Z\\AppData\\Roaming",
                                       env_from({})),
            "D:\\Profiles\\Z\\AppData\\Roaming\\moLink",
            "windows: the resolved roaming folder wins");
  expect_eq(platform::config_directory(
                os_family::windows, std::string(),
                env_from({{"APPDATA", "C:\\Users\\Z\\AppData\\Roaming"}})),
            "C:\\Users\\Z\\AppData\\Roaming\\moLink",
            "windows: no roaming answer falls back to APPDATA");
  expect_eq(platform::config_directory(os_family::windows, std::string(),
                                       env_from({})),
            std::string(), "windows: no roaming folder means no directory");

  expect_eq(platform::config_directory(os_family::macos, std::string(),
                                       env_from({{"HOME", "/Users/z"}})),
            "/Users/z/Library/Application Support/moLink",
            "macos: config lives under Application Support");
  expect_eq(platform::config_directory(os_family::macos, std::string(),
                                       env_from({})),
            std::string(), "macos: no HOME means no directory");

  expect_eq(platform::config_directory(
                os_family::linux_, std::string(),
                env_from({{"HOME", "/home/z"}, {"XDG_CONFIG_HOME", "/cfg/z"}})),
            "/cfg/z/molink", "linux: XDG_CONFIG_HOME wins over ~/.config");
  expect_eq(platform::config_directory(os_family::linux_, std::string(),
                                       env_from({{"HOME", "/home/z"}})),
            "/home/z/.config/molink", "linux: fallback under ~/.config");
  expect_eq(platform::config_directory(os_family::linux_, std::string(),
                                       env_from({})),
            std::string(), "linux: no environment means no directory");
}

void test_parent_directory() {
  // Windows keeps the drive root intact and accepts either separator; the
  // other families only know '/'.
  expect_eq(platform::parent_directory(
                os_family::windows,
                "C:\\Program Files\\moLink\\molink-core.exe"),
            "C:\\Program Files\\moLink",
            "windows: the file name is dropped");
  expect_eq(platform::parent_directory(os_family::windows,
                                       "C:\\Program Files\\moLink\\"),
            "C:\\Program Files",
            "windows: a trailing separator names the directory itself");
  expect_eq(platform::parent_directory(os_family::windows, "C:\\Users\\Z\\a/b"),
            "C:\\Users\\Z\\a", "windows: forward slashes separate too");
  expect_eq(platform::parent_directory(os_family::windows, "C:\\"), "C:\\",
            "windows: the drive root is its own parent");
  expect_eq(platform::parent_directory(os_family::windows, "molink-core.exe"),
            std::string(), "windows: a bare file name has no directory");

  expect_eq(platform::parent_directory(
                os_family::macos,
                "/Applications/moLink.app/Contents/MacOS/molink-core"),
            "/Applications/moLink.app/Contents/MacOS",
            "macos: the bundle executable directory");
  expect_eq(platform::parent_directory(os_family::linux_, "/opt/molink/bin"),
            "/opt/molink", "linux: the parent of a directory path");
  expect_eq(platform::parent_directory(os_family::linux_, "/opt/"), "/",
            "linux: a top-level directory sits under the root");
  expect_eq(platform::parent_directory(os_family::linux_, "/"), "/",
            "linux: the root is its own parent");
  expect_eq(platform::parent_directory(os_family::linux_, "molink-core"),
            std::string(), "linux: a bare file name has no directory");
  expect_eq(platform::parent_directory(os_family::linux_, ""), std::string(),
            "an empty path has no parent");
}

void test_executable_path() {
  const std::string exe = platform::executable_path();
  expect(!exe.empty(), "executable_path finds the running binary");
  expect(std::filesystem::path(exe).is_absolute(),
         "executable_path is absolute");
  expect(std::filesystem::exists(exe),
         "executable_path names a file that exists");
  expect(exe.find("platform-paths-test") != std::string::npos,
         "executable_path names this test binary");
  const std::string dir = platform::executable_directory();
  expect(!dir.empty(), "executable_directory is derived from the path");
  expect(exe.compare(0, dir.size(), dir) == 0,
         "executable_directory is a prefix of the executable path");
}

void test_log_directory_windows() {
  using platform::log_directory;
  const auto installed = [](const std::string& path) {
    return path == "C:\\ProgramData\\moLink";
  };
  const auto absent = [](const std::string&) { return false; };
  const env_lookup service_env =
      env_from({{"ProgramData", "C:\\ProgramData"},
                {"LOCALAPPDATA", "C:\\Users\\Z\\AppData\\Local"},
                {"APPDATA", "C:\\Users\\Z\\AppData\\Roaming"}});

  // The installer's directory exists: the service and the desktop user share
  // one log location.
  expect_eq(log_directory(os_family::windows, service_env, installed),
            "C:\\ProgramData\\moLink\\logs",
            "windows: ProgramData logs when the installer made the directory");
  // A portable run cannot write there: per-user data directory instead.
  expect_eq(log_directory(os_family::windows, service_env, absent),
            "C:\\Users\\Z\\AppData\\Local\\moLink\\logs",
            "windows: LOCALAPPDATA fallback for a portable run");
  // A service account with a stripped environment keeps only %APPDATA%.
  expect_eq(log_directory(os_family::windows,
                          env_from({{"APPDATA", "C:\\Users\\Z\\AppData\\Roaming"}}),
                          absent),
            "C:\\Users\\Z\\AppData\\Roaming\\moLink\\logs",
            "windows: APPDATA is the last per-user fallback");
  // Nothing set at all: still a usable absolute path, never empty.
  expect_eq(log_directory(os_family::windows, env_from({}), absent),
            "C:\\ProgramData\\moLink\\logs",
            "windows: ProgramData spelling survives an empty environment");
  // A redirected ProgramData is honoured for the probe and the fallback.
  expect_eq(log_directory(os_family::windows,
                          env_from({{"ProgramData", "D:\\Corp\\Data"}}),
                          installed),
            "D:\\Corp\\Data\\moLink\\logs",
            "windows: redirected ProgramData is used verbatim");
}

void test_log_directory_posix() {
  using platform::log_directory;
  const auto absent = [](const std::string&) { return false; };
  expect_eq(log_directory(os_family::macos,
                          env_from({{"HOME", "/Users/z"}}), absent),
            "/Users/z/Library/Logs/moLink", "macos: logs live in Library/Logs");
  expect_eq(log_directory(os_family::macos, env_from({}), absent), "",
            "macos: no HOME means no log directory");
  expect_eq(log_directory(os_family::linux_,
                          env_from({{"XDG_DATA_HOME", "/data/z"},
                                    {"HOME", "/home/z"}}),
                          absent),
            "/data/z/molink/logs", "linux: XDG_DATA_HOME wins");
  expect_eq(log_directory(os_family::linux_, env_from({{"HOME", "/home/z"}}),
                          absent),
            "/home/z/.local/share/molink/logs",
            "linux: XDG_DATA_HOME unset falls back to ~/.local/share");
  expect_eq(log_directory(os_family::linux_, env_from({}), absent), "",
            "linux: no HOME means no log directory");
}

void test_host_log_directory() {
  // The host wrapper probes the real filesystem; on Linux and macOS the probe
  // is never consulted, so the answer must equal the pure rule.
  expect_eq(platform::log_directory(),
            platform::log_directory(
                platform::host_os(), platform::process_env(),
                [](const std::string&) { return false; },
                platform::host_only_product()),
            "the host log directory follows the pure rule");
}

/// A core under the other product's install directory belongs to that product.
/// The helper refuses to adopt it even when it otherwise reuses any core.
void test_foreign_product_core_paths() {
  const std::string other = platform::product_path_names(
                                os_family::windows, true)
                                .data;
  expect(other == "moLinkHost", "windows: host-only leaf is moLinkHost");
  expect(platform::path_is_under_product_dir(
             "C:\\Program Files (x86)\\moLinkHost\\molink-core.exe", other,
             os_family::windows),
         "windows: a core in the host-only install directory is foreign");
  expect(platform::path_is_under_product_dir(
             "c:/program files (x86)/MOLINKHOST/molink-core.exe", other,
             os_family::windows),
         "windows: separators and case do not hide a foreign core");
  expect(!platform::path_is_under_product_dir(
             "C:\\Program Files (x86)\\moLinkHost2\\molink-core.exe", other,
             os_family::windows),
         "windows: a longer directory name is not the product directory");
  expect(!platform::path_is_under_product_dir(
             "C:\\Program Files\\moLink\\molink-core.exe", other,
             os_family::windows),
         "windows: the full product's install directory is not foreign");
  expect(!platform::path_is_under_product_dir(
             "C:\\Program Files\\moLinkHostBackup\\x\\moLinkHost2.dll", other,
             os_family::windows),
         "windows: only whole path components count");
  // POSIX is case-sensitive: a different spelling is a different directory.
  expect(platform::path_is_under_product_dir(
             "/opt/molink-host/bin/molink-core", "molink-host",
             os_family::linux_),
         "linux: the host-only install directory is foreign");
  expect(!platform::path_is_under_product_dir(
             "/opt/Molink-Host/bin/molink-core", "molink-host",
             os_family::linux_),
         "linux: names stay case-sensitive");
  expect(!platform::path_is_under_product_dir(std::string(), other,
                                              os_family::windows),
         "an unknown path is never foreign");
}

void test_product_named_directories() {
  // The two products can be installed under one account; every per-user path
  // must name its product. These are the host-only spellings the core and the
  // host shell resolve, asserted on any host.
  const auto roaming = env_from({{"APPDATA", "C:\\Users\\Z\\AppData\\Roaming"}});
  expect_eq(platform::config_directory(os_family::windows, std::string(),
                                       roaming, true),
            "C:\\Users\\Z\\AppData\\Roaming\\moLinkHost",
            "windows: host-only config is not the full product's");
  expect_eq(platform::config_directory(
                os_family::macos, std::string(), env_from({{"HOME", "/Users/z"}}),
                true),
            "/Users/z/Library/Application Support/moLinkHost",
            "macos: host-only config is not the full product's");
  expect_eq(platform::config_directory(
                os_family::linux_, std::string(),
                env_from({{"HOME", "/home/z"}, {"XDG_CONFIG_HOME", "/cfg/z"}}),
                true),
            "/cfg/z/molink-host",
            "linux: host-only config is not the full product's");
  expect_eq(platform::config_directory(os_family::windows, std::string(),
                                       env_from({}), true),
            std::string(),
            "windows: host-only still never invents a base");

  const auto installed = [](const std::string& path) {
    return path == "C:\\ProgramData\\moLinkHost";
  };
  const auto absent = [](const std::string&) { return false; };
  expect_eq(platform::log_directory(os_family::windows,
                                    env_from({{"ProgramData", "C:\\ProgramData"}}),
                                    installed, true),
            "C:\\ProgramData\\moLinkHost\\logs",
            "windows: host-only logs live in its own ProgramData tree");
  expect_eq(platform::log_directory(
                os_family::windows,
                env_from({{"LOCALAPPDATA", "C:\\Users\\Z\\AppData\\Local"}}),
                absent, true),
            "C:\\Users\\Z\\AppData\\Local\\moLinkHost\\logs",
            "windows: host-only portable fallback keeps the product name");
  expect_eq(platform::log_directory(os_family::macos,
                                    env_from({{"HOME", "/Users/z"}}), absent,
                                    true),
            "/Users/z/Library/Logs/moLinkHost",
            "macos: host-only logs are separate");
  expect_eq(platform::log_directory(os_family::linux_,
                                    env_from({{"HOME", "/home/z"}}), absent,
                                    true),
            "/home/z/.local/share/molink-host/logs",
            "linux: host-only logs are separate");

  // This build's own answer must carry the product leaf its compile-time
  // option selected: a host-only core that forgot to pass the flag would land
  // back in the full product's directory.
  const platform::product_names names = platform::product_path_names(
      platform::host_os(), platform::host_only_product());
  const std::string config = platform::config_directory();
  expect(!config.empty(), "this host resolves a configuration directory");
  expect(config.size() >= std::string(names.config).size() &&
             config.compare(config.size() - std::string(names.config).size(),
                            std::string(names.config).size(), names.config) == 0,
         "the host configuration directory ends with this product's name");
  const std::string logs = platform::log_directory();
  if (!logs.empty())
    expect(logs.find(std::string("/") + names.data) != std::string::npos ||
               logs.find(std::string("\\") + names.data) != std::string::npos,
           "the host log directory names this product");
#if defined(MOLINK_HOST_ONLY_BUILD) && MOLINK_HOST_ONLY_BUILD
  expect(platform::host_only_product(),
         "a host-only build reports the host-only product");
#else
  expect(!platform::host_only_product(),
         "a full build reports the full product");
#endif
}

void test_session_service_names() {
  // The backend's service name and session pipe are product-scoped. A
  // host-only core that keeps the full product's name stops/starts the wrong
  // service and connects to the wrong pipe; the host-only service registers
  // "moLinkHost" and listens on its own pipe, which the same rule must yield.
  expect_eq(std::string(platform::session_service_name(false)), "moLinkSession",
            "full product keeps the historical service name");
  expect_eq(std::string(platform::session_service_name(true)), "moLinkHost",
            "host-only service name is moLinkHost");
  expect_eq(platform::session_pipe_name(false),
            "\\\\.\\pipe\\molink-session",
            "full product keeps the historical session pipe");
  expect_eq(platform::session_pipe_name(true),
            "\\\\.\\pipe\\molink-session-moLinkHost",
            "host-only session pipe is product scoped");
  expect(platform::session_pipe_name(true) != platform::session_pipe_name(false),
         "the two products never share one pipe name");
}

void test_helper_pipe_names() {
  // Capture, input and the terminal all reach the helper through one pipe; the
  // two products install the same helper build, so a shared name makes one
  // product's `quit` stop the other product's core (#560). The full product
  // must keep the historical name for old cores during an upgrade.
  using molink::terminal_bridge::input_pipe_name;
  using molink::terminal_bridge::pipe_name;
  expect(pipe_name(false) == L"\\\\.\\pipe\\molink-secure",
         "full product keeps the historical secure pipe");
  expect(pipe_name(true) == L"\\\\.\\pipe\\molink-secure-moLinkHost",
         "host-only secure pipe is product scoped");
  expect(pipe_name(true) != pipe_name(false),
         "the two products never share the secure pipe");
  expect(input_pipe_name(false) == L"\\\\.\\pipe\\molink-secure-input",
         "full product keeps the historical input pipe");
  expect(input_pipe_name(true) == L"\\\\.\\pipe\\molink-secure-input-moLinkHost",
         "host-only input pipe is product scoped");
  expect(input_pipe_name(true) != input_pipe_name(false),
         "the two products never share the input pipe");
}

void test_utf16_home() {
  // A zh-CN profile name is the case the narrow environment cannot express:
  // read through the ANSI code page it would arrive as question marks or
  // replacement bytes, and every path built from it would be wrong.
  const std::string zhangwei = "张伟";
  const platform::env_lookup_utf16 profile =
      [](const char16_t* name) -> std::u16string {
    const std::u16string key(name);
    if (key == u"USERPROFILE") return u"C:\\Users\\张伟";
    return std::u16string();
  };
  expect_eq(platform::home_directory_utf16(os_family::windows, profile),
            "C:\\Users\\" + zhangwei,
            "windows: USERPROFILE survives as UTF-8");

  // The documented fallback keeps the same encoding.
  const platform::env_lookup_utf16 drive_share =
      [](const char16_t* name) -> std::u16string {
    const std::u16string key(name);
    if (key == u"HOMEDRIVE") return u"D:";
    if (key == u"HOMEPATH") return u"\\用户\\张伟";
    return std::u16string();
  };
  expect_eq(platform::home_directory_utf16(os_family::windows, drive_share),
            "D:\\用户\\" + zhangwei,
            "windows: HOMEDRIVE+HOMEPATH fallback keeps UTF-8");

  // Nothing set still answers a usable root rather than an empty string.
  const platform::env_lookup_utf16 empty =
      [](const char16_t*) -> std::u16string { return std::u16string(); };
  expect_eq(platform::home_directory_utf16(os_family::windows, empty), "C:\\",
            "windows: no profile falls back to C:\\");
  expect_eq(platform::home_directory_utf16(os_family::macos, empty), "/",
            "macos: no HOME falls back to /");

  // Non-BMP characters travel as a surrogate pair and must come out as one
  // four-byte sequence, not two replacement characters.
  const platform::env_lookup_utf16 emoji =
      [](const char16_t* name) -> std::u16string {
    return std::u16string(name) == u"USERPROFILE" ? u"C:\\Users\\\U0001F600"
                                                  : std::u16string();
  };
  expect_eq(platform::home_directory_utf16(os_family::windows, emoji),
            "C:\\Users\\\xF0\x9F\x98\x80",
            "windows: a surrogate pair becomes one UTF-8 sequence");

  // A damaged environment value becomes U+FFFD instead of invalid UTF-8.
  expect_eq(platform::utf16_to_utf8(std::u16string(1, u'\xD83D')),
            "\xEF\xBF\xBD", "a lone high surrogate becomes U+FFFD");
  expect_eq(platform::utf16_to_utf8(std::u16string(1, u'\xDC00')),
            "\xEF\xBF\xBD", "a lone low surrogate becomes U+FFFD");
  expect_eq(platform::utf16_to_utf8(std::u16string()), std::string(),
            "empty UTF-16 stays empty");

  // The same rule answers POSIX from a wide block too (macOS/Linux tests
  // inject one so the conversion is asserted instead of assumed).
  const platform::env_lookup_utf16 posix =
      [](const char16_t* name) -> std::u16string {
    return std::u16string(name) == u"HOME" ? u"/home/张伟" : std::u16string();
  };
  expect_eq(platform::home_directory_utf16(os_family::linux_, posix),
            "/home/" + zhangwei, "linux: wide HOME becomes UTF-8");
}

void test_host_identity() {
  // The convenience wrappers must agree with the explicit-family calls for
  // this build's own OS, so a caller cannot drift from the tested policy.
#if defined(_WIN32)
  const os_family expected = os_family::windows;
#elif defined(__APPLE__)
  const os_family expected = os_family::macos;
#else
  const os_family expected = os_family::linux_;
#endif
  expect(platform::host_os() == expected, "host_os matches the build target");
  expect_eq(platform::os_name(expected), platform::os_name(platform::host_os()),
            "os_name names the host family");
  expect(!platform::home_directory().empty(),
         "the real-environment home is never empty");
  expect(platform::clipboard_cache_directory().find(
             platform::cache_root(platform::host_os(),
                                  platform::process_env())) == 0,
         "the real staging path derives from the host cache root");
}

}  // namespace

int main() {
  test_windows_local_appdata();
  test_windows_fallbacks();
  test_macos();
  test_linux();
  test_echo_path_key();
  test_download_root_and_system_roots();
  test_config_directory();
  test_parent_directory();
  test_executable_path();
  test_log_directory_windows();
  test_log_directory_posix();
  test_host_log_directory();
  test_product_named_directories();
  test_session_service_names();
  test_helper_pipe_names();
  test_foreign_product_core_paths();
  test_utf16_home();
  test_host_identity();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
