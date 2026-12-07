// Child-process helpers the updater relies on: wait for an installer and read
// its exit code, start a detached helper that outlives this process, and
// report a program that cannot be executed instead of pretending it started.
// Everything here runs real processes, so a regression in the fork/exec or
// CreateProcess path fails on the CI host instead of at install time.
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "platform/child_process.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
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

#if defined(_WIN32)
const char* kMissingProgram = "Z:\\molink-test\\missing-program.exe";

std::vector<std::string> exit_command(int code) {
  return {"cmd.exe", "/c", "exit", std::to_string(code)};
}

/// cmd.exe rewrites the redirect target relative to the current directory, so
/// the marker is written next to the test binary and removed afterwards.
std::vector<std::string> write_command(const fs::path& marker) {
  return {"cmd.exe", "/c",
          "echo started> \"" + marker.string() + "\""};
}
#else
const char* kMissingProgram = "/nonexistent/molink-test-missing-program";

std::vector<std::string> exit_command(int code) {
  return {"/bin/sh", "-c", "exit " + std::to_string(code)};
}

std::vector<std::string> write_command(const fs::path& marker) {
  return {"/bin/sh", "-c", "printf started > '" + marker.string() + "'"};
}
#endif

bool wait_for_file(const fs::path& path, int milliseconds) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < deadline) {
    std::error_code ec;
    if (fs::exists(path, ec)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return fs::exists(path);
}

std::string read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  return text;
}

}  // namespace

int main() {
  // An empty command list is a caller bug; it must not fork anything and must
  // say why, because the install path turns that into a user-visible error.
  {
    std::string error;
    expect(platform::run_and_wait({}, &error) == -1,
           "an empty command list fails");
    expect(!error.empty(), "the empty command list reports an error");
  }

  // The installer's exit code reaches the caller unchanged, both zero and a
  // failure code: the update result and the "authorization cancelled" branch
  // are decided from it.
  {
    std::string error;
    expect(platform::run_and_wait(exit_command(0), &error) == 0,
           "a successful command reports exit code 0");
    expect(error.empty(), "a successful command leaves the error empty");
  }
  {
    std::string error;
    expect(platform::run_and_wait(exit_command(7), &error) == 7,
           "a failing command reports its exit code");
  }

  // A detached launch must survive the parent returning, and its process
  // group must not be tied to ours, so the marker is written by the child
  // while the test keeps running.
  {
    const fs::path marker =
        fs::temp_directory_path() / "molink-child-process-marker.txt";
    std::error_code ec;
    fs::remove(marker, ec);
    std::string error;
    const std::vector<std::string> command = write_command(marker);
    const std::vector<std::string> args(command.begin() + 1, command.end());
    const bool started =
        platform::launch_detached(command.front(), args, &error);
    expect(started, "the detached launcher reports success");
    expect(wait_for_file(marker, 10000),
           "the detached child actually ran");
    expect(read_file(marker).find("started") != std::string::npos,
           "the detached child produced its output");
    fs::remove(marker, ec);
  }

  // The failure that used to be silent: a program that does not exist must be
  // reported at launch time, not after the host has already stopped itself.
  {
    std::string error;
    expect(!platform::launch_detached(kMissingProgram, {}, &error),
           "launching a missing program fails");
    expect(!error.empty(), "the failed launch reports an error");
  }

  // An empty program is a caller bug on every platform.
  {
    std::string error;
    expect(!platform::launch_detached("", {}, &error),
           "launching an empty program fails");
  }

  // The portable update helper is a batch script. Windows hands it to
  // cmd.exe; every other host has no portable build and must say so rather
  // than report a launch of a cmd.exe that is not installed.
  {
    const fs::path marker =
        fs::temp_directory_path() / "molink-update-helper-marker.txt";
    std::error_code ec;
    fs::remove(marker, ec);
#if defined(_WIN32)
    const fs::path script =
        fs::temp_directory_path() / "molink-test-apply-update.bat";
    {
      std::ofstream out(script, std::ios::binary | std::ios::trunc);
      out << "@echo off\r\necho started> \"" << marker.string() << "\"\r\n";
    }
    std::string error;
    expect(platform::launch_update_helper(script.string(), &error),
           "the update helper starts on Windows");
    expect(wait_for_file(marker, 10000),
           "the batch helper actually ran");
    fs::remove(marker, ec);
    fs::remove(script, ec);
#else
    std::string error;
    expect(!platform::launch_update_helper("/tmp/molink-apply-update.bat",
                                          &error),
           "the update helper is refused off Windows");
    expect(error.find("Windows") != std::string::npos,
           "the refusal names the platform");
    expect(!fs::exists(marker),
           "no helper process was started off Windows");
#endif
  }

  // Replacing the process image can only succeed by not returning; the
  // failure answer keeps the updater's fallback path reachable.
  {
    expect(!platform::replace_process(kMissingProgram),
           "replacing with a missing program returns");
    expect(!platform::replace_process(""),
           "replacing with an empty program returns");
  }

  // Pid 0 never names a process; Linux can answer for a live pid while other
  // POSIX hosts deliberately answer empty.
  {
    expect(platform::parent_process_name(0).empty(),
           "pid 0 has no process name");
    expect(platform::parent_process_name(-1).empty(),
           "a negative pid has no process name");
#if defined(__linux__) || defined(_WIN32)
    const long self = static_cast<long>(
#if defined(_WIN32)
        GetCurrentProcessId()
#else
        ::getpid()
#endif
    );
    const std::string name = platform::parent_process_name(self);
    expect(!name.empty(), "a live pid reports a name");
    expect(name.find('/') == std::string::npos &&
               name.find('\\') == std::string::npos,
           "the reported name is a base name");
#endif
  }

  std::printf("platform_child_process: %d checks, %d failures\n", checks,
              failures);
  return failures == 0 ? 0 : 1;
}
