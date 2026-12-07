#include "platform/file_mode.h"

#include <filesystem>

#if !defined(_WIN32)
#include <cerrno>
#include <cstring>
#include <sys/stat.h>
#endif

namespace molink::platform {

bool make_executable(const std::string& path, std::string* error) {
  if (path.empty()) {
    if (error != nullptr) *error = "no file to make executable";
    return false;
  }
#if defined(_WIN32)
  // Executability comes from the file name; there are no mode bits to set.
  // The existence check is what the install flow needs: a staged file that
  // vanished must fail here, not after the running image was replaced.
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    if (error != nullptr) {
      *error = "the update file is missing: " + path;
    }
    return false;
  }
  return true;
#else
  if (::chmod(path.c_str(), 0755) != 0) {
    const int code = errno;
    if (error != nullptr) {
      *error = "cannot make " + path + " executable: " +
               std::strerror(code);
    }
    return false;
  }
  return true;
#endif
}

}  // namespace molink::platform
