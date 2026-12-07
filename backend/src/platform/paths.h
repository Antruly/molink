#pragma once

#include <cstdlib>
#include <functional>
#include <string>

namespace molink::platform {

/// Which OS's path conventions to apply.
///
/// The host's own family is fixed at compile time (`host_os()`), but every
/// rule below is a pure function of the family and an environment lookup, so
/// a Linux build can still assert the Windows and macOS layouts in a test.
enum class os_family : unsigned char { windows, macos, linux_ };

inline const char* os_name(os_family os) {
  switch (os) {
    case os_family::windows:
      return "windows";
    case os_family::macos:
      return "macos";
    case os_family::linux_:
      break;
  }
  return "linux";
}

inline os_family host_os() {
#if defined(_WIN32)
  return os_family::windows;
#elif defined(__APPLE__)
  return os_family::macos;
#else
  return os_family::linux_;
#endif
}

/// Environment lookup. Production passes `process_env()`; tests pass a map so
/// no real variable has to be set or cleared.
using env_lookup = std::function<std::string(const char*)>;

inline env_lookup process_env() {
  return [](const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr ? std::string(value) : std::string();
  };
}

/// User home directory: %USERPROFILE%, then %HOMEDRIVE%%HOMEPATH%, on Windows;
/// $HOME elsewhere. "/" (or "C:\\") when nothing is set, so callers always get
/// a usable base instead of an empty string.
inline std::string home_directory(os_family os, const env_lookup& env) {
  if (os == os_family::windows) {
    const std::string profile = env("USERPROFILE");
    if (!profile.empty()) return profile;
    const std::string drive = env("HOMEDRIVE");
    const std::string share = env("HOMEPATH");
    if (!drive.empty() && !share.empty()) return drive + share;
    return "C:\\";
  }
  const std::string home = env("HOME");
  return home.empty() ? "/" : home;
}

/// This product's per-user cache root before any payload suffix:
/// `%LOCALAPPDATA%\moLink\cache`, `~/Library/Caches/moLink`, or
/// `$XDG_CACHE_HOME/molink` (`~/.cache/molink` when the variable is unset).
inline std::string cache_root(os_family os, const env_lookup& env) {
  if (os == os_family::windows) {
    const std::string local = env("LOCALAPPDATA");
    return !local.empty()
               ? local + "\\moLink\\cache"
               : home_directory(os, env) + "\\AppData\\Local\\moLink\\cache";
  }
  if (os == os_family::macos) {
    return home_directory(os, env) + "/Library/Caches/moLink";
  }
  const std::string xdg = env("XDG_CACHE_HOME");
  const std::string base =
      !xdg.empty() ? xdg : home_directory(os, env) + "/.cache";
  return base + "/molink";
}

/// Where files copied from a remote clipboard are materialised. They are cache
/// data (the OS clipboard references them), not configuration.
inline std::string clipboard_cache_directory(os_family os,
                                             const env_lookup& env) {
  return cache_root(os, env) +
         (os == os_family::windows ? "\\clipboard" : "/clipboard");
}

/// Where the viewer mounts remote clipboard files for on-demand reads. Only
/// the FUSE path uses it; everything else falls back to the staging directory.
inline std::string clipboard_virtual_directory(os_family os,
                                               const env_lookup& env) {
  return cache_root(os, env) + (os == os_family::windows ? "\\clip" : "/clip");
}

/// Comparison key for a local path. Windows paths are case-insensitive, so
/// they are folded to lower case first; every platform then maps separators to
/// '/' so a path echoed back from a remote host matches the local spelling.
inline std::string echo_path_key(os_family os, std::string path) {
  if (os == os_family::windows) {
    for (char& c : path) {
      if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
  }
  for (char& c : path) {
    if (c == '\\') c = '/';
  }
  return path;
}

/// Host conveniences: the caller's own OS driven by the real environment.
inline std::string home_directory() {
  return home_directory(host_os(), process_env());
}
inline std::string clipboard_cache_directory() {
  return clipboard_cache_directory(host_os(), process_env());
}
inline std::string clipboard_virtual_directory() {
  return clipboard_virtual_directory(host_os(), process_env());
}
inline std::string echo_path_key(std::string path) {
  return echo_path_key(host_os(), std::move(path));
}

}  // namespace molink::platform
