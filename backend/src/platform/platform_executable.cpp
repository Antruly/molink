#include "platform/executable.h"

#include <filesystem>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>

#include <vector>
#endif

namespace molink::platform {
namespace {

#if defined(__APPLE__)
constexpr std::size_t kApplePathInitialSize = 1024;
#endif

}  // namespace

std::string executable_path() {
#if defined(_WIN32)
  wchar_t buffer[MAX_PATH * 8] = {};
  const DWORD length = GetModuleFileNameW(
      nullptr, buffer,
      static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0])));
  if (length == 0 || length >= sizeof(buffer) / sizeof(buffer[0])) {
    return std::string();
  }
  const int needed =
      WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(length),
                          nullptr, 0, nullptr, nullptr);
  if (needed <= 0) return std::string();
  std::string out(static_cast<std::size_t>(needed), '\0');
  WideCharToMultiByte(CP_UTF8, 0, buffer, static_cast<int>(length), out.data(),
                      needed, nullptr, nullptr);
  return out;
#elif defined(__APPLE__)
  uint32_t size = kApplePathInitialSize;
  std::vector<char> buffer(size, '\0');
  // The buffer can be too small on a deep bundle path: the call then reports
  // the required size and has to be repeated.
  if (_NSGetExecutablePath(buffer.data(), &size) != 0) {
    if (size == 0) return std::string();
    buffer.assign(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) != 0) return std::string();
  }
  const std::size_t length = std::char_traits<char>::length(buffer.data());
  buffer.resize(length);
  std::error_code ec;
  const std::filesystem::path resolved = std::filesystem::weakly_canonical(
      std::filesystem::path(std::string(buffer.data(), length)), ec);
  return ec ? std::string(buffer.data(), length) : resolved.string();
#elif defined(__linux__)
  std::error_code ec;
  const std::filesystem::path target =
      std::filesystem::read_symlink("/proc/self/exe", ec);
  if (ec) return std::string();
  return target.string();
#else
  return std::string();
#endif
}

}  // namespace molink::platform
