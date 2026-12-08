#include "platform/file_descriptor.h"

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace molink::platform {

int open_exclusive_write(const std::filesystem::path& path) {
#if defined(_WIN32)
  // `_wopen` keeps a non-ASCII directory name intact; the narrow spelling
  // would go through the ANSI code page and lose it.
  return _wopen(path.c_str(), _O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY,
                _S_IREAD | _S_IWRITE);
#else
  return ::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
#endif
}

void close_file_descriptor(int handle) {
#if defined(_WIN32)
  _close(handle);
#else
  ::close(handle);
#endif
}

}  // namespace molink::platform
