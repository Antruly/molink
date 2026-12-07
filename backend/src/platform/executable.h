#pragma once

#include <string>

#include "platform/paths.h"

namespace molink::platform {

/// Absolute path of the running executable, UTF-8, or empty when the OS will
/// not tell us. One implementation for every caller: Windows asks
/// GetModuleFileNameW, macOS uses _NSGetExecutablePath (there is no
/// /proc/self/exe there), Linux reads /proc/self/exe.
std::string executable_path();

/// Directory holding the executable; empty when executable_path() fails.
inline std::string executable_directory() {
  return parent_directory(host_os(), executable_path());
}

}  // namespace molink::platform
