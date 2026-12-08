#pragma once

#include <string>

#if !defined(_WIN32)
#include <cstring>
#endif

namespace molink::platform {

/// Human-readable text for a system error number.
///
/// libuv and libuvcpp report system failures as negative errno values, so this
/// accepts either sign. uv_strerror() cannot be used: the Windows release kit
/// links libuv statically without exporting it, which is an unresolved symbol
/// on the Windows core build. POSIX answers through strerror(); Windows has no
/// equivalent and returns an empty string, leaving the caller's fixed table or
/// its numeric fallback in charge.
inline std::string system_error_text(int code) {
#if defined(_WIN32)
  (void)code;
  return std::string();
#else
  const char* text = std::strerror(code < 0 ? -code : code);
  return text == nullptr ? std::string() : std::string(text);
#endif
}

}  // namespace molink::platform
