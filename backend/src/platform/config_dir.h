#pragma once

// Per-user configuration directory, the one place the host keeps settings,
// identity, TLS material and the 2FA key. Header-inline like private_file.h so
// every test target that compiles identity.cpp gets the rule without adding a
// new source file (and without the target suddenly needing platform_host.cpp,
// whose session helper drags in a much larger dependency set).

#include <string>

#include "platform/paths.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <shlobj.h>
#include <windows.h>
#endif

namespace molink::platform {

/// `%APPDATA%\moLink`, `~/Library/Application Support/moLink` or
/// `$XDG_CONFIG_HOME/molink` (`~/.config/molink` when the variable is unset).
///
/// Windows asks the shell for the roaming folder first: a redirected profile
/// does not always match %APPDATA%, and a service account started with a
/// stripped environment would otherwise have no directory at all. Empty when
/// no base can be determined, so callers ask instead of guessing.
inline std::string config_directory() {
#if defined(_WIN32)
  std::string roaming;
  PWSTR raw = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr,
                                     &raw))) {
    const int needed =
        WideCharToMultiByte(CP_UTF8, 0, raw, -1, nullptr, 0, nullptr, nullptr);
    if (needed > 1) {
      roaming.resize(static_cast<std::size_t>(needed - 1));
      WideCharToMultiByte(CP_UTF8, 0, raw, -1, roaming.data(), needed, nullptr,
                          nullptr);
    }
    CoTaskMemFree(raw);
  }
  return config_directory(os_family::windows, roaming, process_env(),
                          host_only_product());
#else
  return config_directory(host_os(), std::string(), process_env(),
                          host_only_product());
#endif
}

}  // namespace molink::platform
