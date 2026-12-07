// Per-OS home/cache/clipboard path policy, without touching the real
// environment: every rule takes an explicit family and an env lookup.
#include <cstdio>
#include <map>
#include <string>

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
  test_host_identity();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
