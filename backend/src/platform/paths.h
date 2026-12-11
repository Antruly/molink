#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <vector>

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

/// Whether `leaf` is one whole directory in `path`, not just a string prefix.
///
/// Both Windows and POSIX paths are accepted (`\\` and `/` both separate), so a
/// path that came from Win32, from std::filesystem or from a URL compares the
/// same. The comparison is case-insensitive on Windows, whose filesystems and
/// product directory names are, and case-sensitive elsewhere.
///
/// Used to keep one moLink product from adopting a core that belongs to the
/// other: `Program Files\\moLinkHost\\molink-core.exe` is under `moLinkHost`,
/// while `Program Files\\moLinkHost2\\...` and `Program Files\\moLink\\...`
/// are not. A prefix test would have accepted the first and last of those.
inline bool path_is_under_product_dir(const std::string& path,
                                      const std::string& leaf,
                                      os_family os) {
  if (path.empty() || leaf.empty()) return false;
  const auto same = [os](char a, char b) {
    if (a == b) return true;
    if (os != os_family::windows) return false;
    // ASCII only: a UTF-8 continuation byte must not be folded.
    const auto lower = [](char c) {
      return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    };
    return lower(a) == lower(b);
  };
  std::size_t begin = 0;
  while (begin <= path.size()) {
    std::size_t end = path.find_first_of("\\/", begin);
    if (end == std::string::npos) end = path.size();
    if (end - begin == leaf.size()) {
      bool equal = true;
      for (std::size_t i = 0; i < leaf.size(); ++i) {
        if (!same(path[begin + i], leaf[i])) {
          equal = false;
          break;
        }
      }
      if (equal) return true;
    }
    if (end == path.size()) break;
    begin = end + 1;
  }
  return false;
}

/// Environment lookup. Production passes `process_env()`; tests pass a map so
/// no real variable has to be set or cleared.
using env_lookup = std::function<std::string(const char*)>;

/// UTF-8 text of a UTF-16 string.
///
/// Windows keeps the environment block and every profile path in UTF-16. Read
/// through the narrow `getenv`, a profile such as `C:\Users\张伟` comes back in
/// the ANSI code page and is mangled before it reaches JSON or a filesystem
/// call, which is why the Windows home lookup below reads the wide block.
/// Lone surrogates become U+FFFD so a damaged value yields a usable path
/// instead of an invalid UTF-8 string on the wire.
inline std::string utf16_to_utf8(const std::u16string& text) {
  std::string out;
  out.reserve(text.size() * 3);
  for (std::size_t i = 0; i < text.size(); ++i) {
    uint32_t code = text[i];
    if (code >= 0xd800 && code <= 0xdbff) {
      const uint32_t low = i + 1 < text.size() ? text[i + 1] : 0;
      if (low >= 0xdc00 && low <= 0xdfff) {
        code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
        ++i;
      } else {
        code = 0xfffd;
      }
    } else if (code >= 0xdc00 && code <= 0xdfff) {
      code = 0xfffd;
    }
    if (code < 0x80) {
      out.push_back(static_cast<char>(code));
    } else if (code < 0x800) {
      out.push_back(static_cast<char>(0xc0 | (code >> 6)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
    } else if (code < 0x10000) {
      out.push_back(static_cast<char>(0xe0 | (code >> 12)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
    } else {
      out.push_back(static_cast<char>(0xf0 | (code >> 18)));
      out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3f)));
      out.push_back(static_cast<char>(0x80 | (code & 0x3f)));
    }
  }
  return out;
}

/// UTF-16 environment lookup, the shape the Windows block really has.
using env_lookup_utf16 = std::function<std::u16string(const char16_t*)>;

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

/// The same rule against a UTF-16 environment block.
///
/// Windows answers this one: the narrow `env_lookup` cannot name a profile
/// whose user name is outside the ANSI code page. POSIX has no wide block, so
/// it is only used by the tests to assert the conversion on every host.
inline std::string home_directory_utf16(os_family os,
                                        const env_lookup_utf16& env) {
  if (os == os_family::windows) {
    const std::string profile = utf16_to_utf8(env(u"USERPROFILE"));
    if (!profile.empty()) return profile;
    const std::string drive = utf16_to_utf8(env(u"HOMEDRIVE"));
    const std::string share = utf16_to_utf8(env(u"HOMEPATH"));
    if (!drive.empty() && !share.empty()) return drive + share;
    return "C:\\";
  }
  const std::string home = utf16_to_utf8(env(u"HOME"));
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

/// Whether this build is the host-only product.
///
/// The two products can be installed side by side under one Windows account,
/// so every per-user path has to name its product. The full build leaves the
/// option off; the host-only core and shell are configured with
/// `-DMOLINK_HOST_ONLY_BUILD=ON`, which is the only thing that flips this.
/// A constant, not a runtime probe: an installed product never changes name.
inline constexpr bool host_only_product() {
#if defined(MOLINK_HOST_ONLY_BUILD) && MOLINK_HOST_ONLY_BUILD
  return true;
#else
  return false;
#endif
}

/// Directory names one product uses on one OS family.
///
/// Windows and macOS keep the camel-case spelling users see in `%APPDATA%` and
/// `Application Support`; Linux uses the lower-case one. The host-only product
/// gets its own name in every family, so identity, settings, TLS material,
/// lock state and logs of the two installs never meet.
struct product_names {
  const char* config;  // leaf under the per-user configuration base
  const char* data;    // leaf under ProgramData / XDG_DATA_HOME, logs below it
};

inline product_names product_path_names(os_family os, bool host_only) {
  if (os == os_family::linux_)
    return host_only ? product_names{"molink-host", "molink-host"}
                     : product_names{"molink", "molink"};
  return host_only ? product_names{"moLinkHost", "moLinkHost"}
                   : product_names{"moLink", "moLink"};
}

/// Windows SCM name of this product's session service. The full product keeps
/// the historical "moLinkSession" (installers, `service_control` and the
/// uninstaller all name it); the host-only product registers "moLinkHost".
///
/// Every caller that used to spell "moLinkSession" in the backend must ask
/// this instead: a host-only core that stops or queries "moLinkSession" is
/// talking to the *other* product's service, and stopping it kills the full
/// product's listener (host-only and full can run side by side).
inline const char* session_service_name(bool host_only) {
  return host_only ? "moLinkHost" : "moLinkSession";
}

/// Named pipe the session service listens on, same product rule as the service
/// name: the full product keeps the historical `\\.\pipe\molink-session`;
/// host-only gets its own so a connection can never reach the other product's
/// service. Two services creating one pipe name also split connections
/// unpredictably, so the name has to be unique per product.
inline std::string session_pipe_name(bool host_only) {
  return host_only ? "\\\\.\\pipe\\molink-session-moLinkHost"
                   : "\\\\.\\pipe\\molink-session";
}

/// Per-user configuration directory: `%APPDATA%\moLink`,
/// `~/Library/Application Support/moLink`, or `$XDG_CONFIG_HOME/molink`
/// (`~/.config/molink` when the variable is unset). The host-only product
/// replaces the leaf with `moLinkHost` / `molink-host` (@p host_only). Empty
/// when the environment names no base at all, so callers ask instead of
/// guessing. @p roaming is the Windows roaming-appdata path the platform layer
/// resolved through the shell API (a redirected profile does not always match
/// %APPDATA%); empty lets the rule fall back to the variable. Pure, so all
/// three spellings are asserted on every host.
inline std::string config_directory(os_family os, const std::string& roaming,
                                    const env_lookup& env,
                                    bool host_only = false) {
  const std::string leaf = product_path_names(os, host_only).config;
  if (os == os_family::windows) {
    const std::string base = !roaming.empty() ? roaming : env("APPDATA");
    return base.empty() ? std::string() : base + "\\" + leaf;
  }
  if (os == os_family::macos) {
    const std::string home = env("HOME");
    return home.empty() ? std::string()
                        : home + "/Library/Application Support/" + leaf;
  }
  const std::string xdg = env("XDG_CONFIG_HOME");
  if (!xdg.empty()) return xdg + "/" + leaf;
  const std::string home = env("HOME");
  return home.empty() ? std::string() : home + "/.config/" + leaf;
}

/// Directory the host writes its diagnostic log files to.
///
/// Windows prefers `%ProgramData%\\moLink\\logs`, the directory the installer
/// creates for the service and the desktop user alike. A portable run by a
/// normal user cannot write there, so when that directory is missing the rule
/// falls back to `%LOCALAPPDATA%\\moLink\\logs` and then
/// `%APPDATA%\\moLink\\logs`; with neither variable set it still answers with
/// the ProgramData spelling instead of an empty string. macOS uses
/// `~/Library/Logs/moLink`, Linux `$XDG_DATA_HOME/molink/logs`
/// (`~/.local/share/molink/logs` when the variable is unset), and both return
/// empty when the environment names no home at all. @p host_only swaps the
/// product leaf for `moLinkHost` / `molink-host`, matching the installer's
/// own tree so the two products never interleave their logs.
///
/// @p directory_exists probes the filesystem and is injected, so the Windows
/// decision tree is asserted on every host instead of only where it runs.
inline std::string log_directory(
    os_family os, const env_lookup& env,
    const std::function<bool(const std::string&)>& directory_exists,
    bool host_only = false) {
  const product_names names = product_path_names(os, host_only);
  if (os == os_family::windows) {
    std::string base = env("ProgramData");
    if (base.empty()) base = "C:\\ProgramData";
    const std::string product = base + "\\" + names.data;
    if (directory_exists(product)) return product + "\\logs";
    const std::string local = env("LOCALAPPDATA");
    if (!local.empty()) return local + "\\" + names.data + "\\logs";
    const std::string appdata = env("APPDATA");
    if (!appdata.empty()) return appdata + "\\" + names.data + "\\logs";
    return product + "\\logs";
  }
  if (os == os_family::macos) {
    const std::string home = env("HOME");
    return home.empty() ? std::string()
                        : home + "/Library/Logs/" + names.config;
  }
  const std::string xdg = env("XDG_DATA_HOME");
  if (!xdg.empty()) return xdg + "/" + names.data + "/logs";
  const std::string home = env("HOME");
  return home.empty() ? std::string()
                      : home + "/.local/share/" + names.data + "/logs";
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

/// Default storage root for files received from a remote device:
/// `%USERPROFILE%\moLink` (`%HOMEDRIVE%%HOMEPATH%` when the profile is unset)
/// on Windows, `$HOME/moLink` elsewhere. Empty only when the environment names
/// no home at all (a stripped service account); callers then ask for a
/// location instead of guessing one. Pure, so both spellings are asserted on
/// every host.
inline std::string download_root_directory(os_family os,
                                           const env_lookup& env) {
  if (os == os_family::windows) {
    std::string home = env("USERPROFILE");
    if (home.empty()) {
      const std::string drive = env("HOMEDRIVE");
      const std::string share = env("HOMEPATH");
      if (!drive.empty() && !share.empty()) home = drive + share;
    }
    return home.empty() ? std::string() : home + "\\moLink";
  }
  const std::string home = env("HOME");
  return home.empty() ? std::string() : home + "/moLink";
}

/// Directories that may never hold received files. Windows asks the
/// environment first (%SystemRoot%, %ProgramFiles%, %ProgramFiles(x86)%,
/// %ProgramData%) and keeps the usual literals for a service whose environment
/// was stripped; POSIX returns the fixed system prefixes, including the macOS
/// ones. Pure, so the Windows list is asserted from a Linux build too.
inline std::vector<std::string> system_roots(os_family os,
                                             const env_lookup& env) {
  std::vector<std::string> roots;
  if (os == os_family::windows) {
    for (const char* name :
         {"SystemRoot", "ProgramFiles", "ProgramFiles(x86)", "ProgramData"}) {
      const std::string value = env(name);
      if (!value.empty()) roots.push_back(value);
    }
    for (const char* literal : {"C:\\Windows", "C:\\Program Files",
                                "C:\\Program Files (x86)",
                                "C:\\ProgramData"}) {
      roots.push_back(literal);
    }
    return roots;
  }
  for (const char* path : {"/usr", "/etc", "/bin", "/sbin", "/lib", "/lib32",
                           "/lib64", "/libx32", "/boot", "/sys", "/proc",
                           "/dev", "/var", "/System", "/Library",
                           "/Applications", "/private", "/cores"}) {
    roots.push_back(path);
  }
  return roots;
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
///
/// Windows reads the wide block here (`_wgetenv`) because the narrow one
/// answers in the ANSI code page; every other family uses `process_env()`.
inline std::string home_directory() {
#if defined(_WIN32)
  return home_directory_utf16(
      os_family::windows, [](const char16_t* name) -> std::u16string {
        // wchar_t is 16 bits on Windows, so the two spellings are the same
        // bytes the system returned.
        const wchar_t* value =
            _wgetenv(reinterpret_cast<const wchar_t*>(name));
        return value == nullptr
                   ? std::u16string()
                   : std::u16string(reinterpret_cast<const char16_t*>(value));
      });
#else
  return home_directory(host_os(), process_env());
#endif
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
inline std::string download_root_directory() {
  return download_root_directory(host_os(), process_env());
}
inline std::string log_directory() {
  return log_directory(
      host_os(), process_env(),
      [](const std::string& path) {
        std::error_code ec;
        return std::filesystem::is_directory(path, ec);
      },
      host_only_product());
}
inline std::vector<std::string> system_roots() {
  return system_roots(host_os(), process_env());
}

}  // namespace molink::platform
