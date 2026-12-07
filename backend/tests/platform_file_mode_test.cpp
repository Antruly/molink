// The executable bit the updater sets before replacing an AppImage. The
// AppImage branch only ever runs on Linux, and a staged file that keeps mode
// 0644 installs fine and then refuses to start, so the rule is asserted
// against a real file on every host instead of being compiled and hoped for.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "platform/file_mode.h"

#if defined(_WIN32)
#else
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

fs::path fresh_file(const char* name) {
  const fs::path path = fs::temp_directory_path() / name;
  std::error_code ec;
  fs::remove(path, ec);
  {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << "#!/bin/sh\nexit 0\n";
  }
#if !defined(_WIN32)
  ::chmod(path.c_str(), 0644);
#endif
  return path;
}

int mode_bits(const fs::path& path) {
#if defined(_WIN32)
  (void)path;
  return -1;  // Windows has no mode bits; the assertions skip this.
#else
  struct stat info {};
  if (::stat(path.c_str(), &info) != 0) return 0;
  return static_cast<int>(info.st_mode & 0777);
#endif
}

std::string read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

}  // namespace

int main() {
  // A freshly copied AppImage arrives 0644; the updater has to make it
  // runnable without touching the bytes it just wrote.
  {
    const fs::path staged = fresh_file("molink-file-mode-staged.AppImage");
    expect(mode_bits(staged) == -1 || (mode_bits(staged) & 0777) == 0644,
           "the staged copy starts without execute bits");
    std::string error = "untouched";
    expect(platform::make_executable(staged.string(), &error),
           "marking a staged file executable succeeds");
    expect(error == "untouched", "success leaves the error untouched");
    expect(mode_bits(staged) == -1 || mode_bits(staged) == 0755,
           "the file ends up 0755");
    expect(read_file(staged).find("exit 0") != std::string::npos,
           "the file content survives the mode change");
    std::error_code ec;
    fs::remove(staged, ec);
  }

  // Re-running the install over an already-executable file must stay 0755;
  // a mode change that strips bits would make the old build unrunnable.
  {
    const fs::path staged = fresh_file("molink-file-mode-already.AppImage");
    std::string error;
    expect(platform::make_executable(staged.string(), &error),
           "an already runnable file still succeeds");
    expect(platform::make_executable(staged.string(), &error),
           "a second call also succeeds");
    expect(mode_bits(staged) == -1 || mode_bits(staged) == 0755,
           "repeating keeps 0755");
    std::error_code ec;
    fs::remove(staged, ec);
  }

  // A staged file that vanished between copy and rename has to fail here.
  // Setting the bit on a path that is gone is the exact case where the
  // installed image would otherwise replace itself with a broken file.
  {
    const fs::path missing =
        fs::temp_directory_path() / "molink-file-mode-missing.AppImage";
    std::error_code ec;
    fs::remove(missing, ec);
    std::string error;
    expect(!platform::make_executable(missing.string(), &error),
           "a missing file is refused");
    expect(!error.empty(), "the refusal explains itself");
  }

  // An empty path is a caller bug, and must not touch whatever the current
  // directory happens to be.
  {
    std::string error;
    expect(!platform::make_executable("", &error),
           "an empty path is refused");
    expect(!error.empty(), "the empty path reports an error");
  }

  std::printf("platform_file_mode: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
