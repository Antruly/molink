// Staging an upload starts by reserving a `.part` path exclusively: a stale
// file from an earlier session must make the reservation fail rather than be
// appended to, and the name has to survive a non-ASCII directory. Both calls
// are now in the platform layer, so the Windows spelling is exercised on a
// Windows host and the POSIX one here, instead of being compiled and hoped for.
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/file_descriptor.h"
#include "platform/file_names.h"
#include "util.h"

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

int checks = 0;
int failures = 0;

namespace fs = std::filesystem;
namespace platform = molink::platform;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

fs::path temp_dir() {
  const fs::path dir = fs::temp_directory_path() / "molink-file-descriptor-test";
  std::error_code ec;
  fs::create_directories(dir, ec);
  return dir;
}

int mode_bits(const fs::path& path) {
#if !defined(_WIN32)
  struct stat info {};
  if (::stat(path.c_str(), &info) != 0) return 0;
  return static_cast<int>(info.st_mode & 0777);
#else
  (void)path;
  return -1;  // Windows has no mode bits; the assertion below skips it.
#endif
}

}  // namespace

int main() {
  const fs::path dir = temp_dir();

  // A free name is created, and a second reservation of the same name fails
  // with EEXIST instead of reopening the file.
  {
    const fs::path target = dir / "fresh.part";
    std::error_code ec;
    fs::remove(target, ec);

    const int handle = platform::open_exclusive_write(target);
    expect(handle >= 0, "a free name is reserved");
    errno = 0;
    const int second = platform::open_exclusive_write(target);
    expect(second < 0, "the second reservation fails");
    expect(errno == EEXIST, "the second reservation reports EEXIST");
    if (second >= 0) platform::close_file_descriptor(second);
    if (handle >= 0) platform::close_file_descriptor(handle);

    expect(fs::exists(target), "the reserved file exists after closing");
    expect(fs::file_size(target) == 0, "the reserved file starts empty");
    expect(mode_bits(target) == -1 || mode_bits(target) == 0600,
           "POSIX reserves at mode 0600");
    fs::remove(target, ec);
  }

  // The descriptor is the real one, not a marker: closing it has to release
  // the handle so the path can be removed on every platform.
  {
    const fs::path target = dir / "released.part";
    std::error_code ec;
    fs::remove(target, ec);
    const int handle = platform::open_exclusive_write(target);
    expect(handle >= 0, "the reservation succeeds twice in a row");
    if (handle >= 0) platform::close_file_descriptor(handle);
    fs::remove(target, ec);
    expect(!fs::exists(target), "the file can be removed once the handle closes");
  }

  // A non-ASCII directory is the case that made the wide Windows spelling
  // necessary: the narrow call would lose the name to the ANSI code page.
  {
    const fs::path wide_dir = dir / molink::path_from_utf8("中文 目录");
    std::error_code ec;
    fs::create_directories(wide_dir, ec);
    const fs::path target = wide_dir / molink::path_from_utf8("上传 文件.part");
    fs::remove(target, ec);

    const int handle = platform::open_exclusive_write(target);
    expect(handle >= 0, "a non-ASCII directory is reserved");
    if (handle >= 0) platform::close_file_descriptor(handle);
    expect(fs::exists(target), "the non-ASCII file exists afterwards");
    expect(mode_bits(target) == -1 || mode_bits(target) == 0600,
           "the non-ASCII file keeps mode 0600");
    fs::remove(target, ec);
    fs::remove(wide_dir, ec);
  }

  // The containment rule the file channel uses now asks the shared name rule
  // instead of lowering bytes itself, so the folding has to match it exactly.
  {
    expect(platform::file_names_equal("Users", "users", true),
           "case folding matches mixed case");
    expect(!platform::file_names_equal("Users", "users", false),
           "case-sensitive comparison keeps mixed case apart");
    expect(platform::file_names_equal(std::string("\xe4\xb8\xad"), std::string("\xe4\xb8\xad"),
                                      true),
           "identical non-ASCII names match");
    expect(!platform::file_names_equal(std::string("\xe4\xb8\xad"), std::string("\xe4\xb8\xae"),
                                       true),
           "non-ASCII names are not folded into each other");
  }

  std::printf("platform_file_descriptor: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
