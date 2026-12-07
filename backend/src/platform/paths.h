#pragma once

#include <algorithm>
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

/// Rewrite a path in the separators the OS uses. Windows accepts `/` in every
/// API but shows `\` back to the user (the file panel, Explorer, cmd), so a
/// path that came from std::filesystem or from a URL is normalised before it
/// goes on the wire; POSIX keeps the string byte for byte. Pure, so both
/// families can be asserted on any host.
inline std::string to_native_separators(std::string path, os_family os) {
  if (os != os_family::windows) return path;
  std::replace(path.begin(), path.end(), '/', '\\');
  return path;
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

/// Directory that contains @p path: the text before the last separator, with
/// trailing separators ignored. A filename with no separator returns empty,
/// and a filesystem root ("/" or "C:\\") is its own parent. Kept pure so the
/// Windows and macOS spellings can be asserted from a Linux build.
inline std::string parent_directory(os_family os, std::string path) {
  if (path.empty()) return std::string();
  const bool windows = os == os_family::windows;
  const std::size_t root_length = windows ? 3 : 1;  // "C:\\" or "/"
  const auto is_separator = [windows](char c) {
    return c == '/' || (windows && c == '\\');
  };
  while (path.size() > root_length && is_separator(path.back())) {
    path.pop_back();
  }
  const std::size_t cut =
      windows ? path.find_last_of("\\/") : path.find_last_of('/');
  if (cut == std::string::npos) return std::string();
  if (cut == 0) return windows ? std::string() : std::string("/");
  std::string parent = path.substr(0, cut);
  if (windows && parent.size() == 2 && parent[1] == ':') parent += '\\';
  while (parent.size() > root_length && is_separator(parent.back())) {
    parent.pop_back();
  }
  return parent;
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
