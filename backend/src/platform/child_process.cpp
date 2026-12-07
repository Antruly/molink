#include "platform/child_process.h"

#include <cerrno>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fstream>
#endif

namespace molink::platform {
namespace {

std::string error_text(const std::string& prefix, int code) {
  return prefix + ": " + std::strerror(code);
}

#if defined(_WIN32)
std::wstring widen(const std::string& value) {
  if (value.empty()) return std::wstring();
  const int needed =
      MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                          static_cast<int>(value.size()), nullptr, 0);
  if (needed <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, value.c_str(),
                      static_cast<int>(value.size()), out.data(), needed);
  return out;
}

/// Quotes every argument. The installer paths come from our own asset names,
/// so they never contain an embedded quote; quoting is enough to survive the
/// spaces in Program Files.
std::string join_command_line(const std::vector<std::string>& argv) {
  std::string quoted;
  for (const std::string& arg : argv) {
    if (!quoted.empty()) quoted += " ";
    quoted += "\"" + arg + "\"";
  }
  return quoted;
}
#endif

}  // namespace

int run_and_wait(const std::vector<std::string>& argv, std::string* error) {
  if (argv.empty()) {
    if (error != nullptr) *error = "no program to run";
    return -1;
  }
#if defined(_WIN32)
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring command = widen(join_command_line(argv));
  if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, nullptr, &startup, &process)) {
    if (error != nullptr) {
      *error = "could not start the installer (error " +
               std::to_string(GetLastError()) + ")";
    }
    return -1;
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return static_cast<int>(code);
#else
  std::vector<char*> raw;
  raw.reserve(argv.size() + 1);
  for (const std::string& arg : argv) {
    raw.push_back(const_cast<char*>(arg.c_str()));
  }
  raw.push_back(nullptr);
  const pid_t pid = ::fork();
  if (pid < 0) {
    if (error != nullptr) *error = error_text("could not fork", errno);
    return -1;
  }
  if (pid == 0) {
    ::execvp(raw[0], raw.data());
    ::_exit(127);
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) {
      if (error != nullptr) *error = error_text("could not wait", errno);
      return -1;
    }
  }
  if (!WIFEXITED(status)) {
    if (error != nullptr) *error = "the child did not exit normally";
    return -1;
  }
  return WEXITSTATUS(status);
#endif
}

bool launch_detached(const std::string& executable,
                     const std::vector<std::string>& args,
                     std::string* error) {
  if (executable.empty()) {
    if (error != nullptr) *error = "no program to launch";
    return false;
  }
#if defined(_WIN32)
  std::string command = "\"" + executable + "\"";
  for (const std::string& arg : args) command += " \"" + arg + "\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring wide_command = widen(command);
  std::wstring working;
  const std::size_t slash = executable.find_last_of("/\\");
  if (slash != std::string::npos && slash > 0) {
    working = widen(executable.substr(0, slash));
  }
  if (!CreateProcessW(nullptr, wide_command.data(), nullptr, nullptr, FALSE,
                      DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, nullptr,
                      working.empty() ? nullptr : working.c_str(), &startup,
                      &process)) {
    if (error != nullptr) {
      *error = "could not launch " + executable + " (error " +
               std::to_string(GetLastError()) + ")";
    }
    return false;
  }
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
  return true;
#else
  std::vector<char*> raw;
  raw.reserve(args.size() + 2);
  raw.push_back(const_cast<char*>(executable.c_str()));
  for (const std::string& arg : args) {
    raw.push_back(const_cast<char*>(arg.c_str()));
  }
  raw.push_back(nullptr);

  // Close-on-exec write end: the parent reads EOF when the child really
  // reached its new image, and the errno when exec failed. Without it a
  // missing binary would look like a launch that exits immediately.
  int pipe_fds[2] = {-1, -1};
  if (::pipe(pipe_fds) != 0) {
    if (error != nullptr) *error = error_text("could not create a pipe", errno);
    return false;
  }
  ::fcntl(pipe_fds[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(pipe_fds[1], F_SETFD, FD_CLOEXEC);

  const pid_t pid = ::fork();
  if (pid < 0) {
    const int saved = errno;
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
    if (error != nullptr) *error = error_text("could not fork", saved);
    return false;
  }
  if (pid == 0) {
    ::close(pipe_fds[0]);
    ::setsid();
    ::execv(raw[0], raw.data());
    const int failed = errno;
    const ssize_t written = ::write(pipe_fds[1], &failed, sizeof(failed));
    (void)written;
    ::_exit(127);
  }

  ::close(pipe_fds[1]);
  int child_errno = 0;
  ssize_t got = 0;
  do {
    got = ::read(pipe_fds[0], &child_errno, sizeof(child_errno));
  } while (got < 0 && errno == EINTR);
  ::close(pipe_fds[0]);
  if (got == static_cast<ssize_t>(sizeof(child_errno))) {
    if (error != nullptr) {
      *error = error_text("could not launch " + executable, child_errno);
    }
    return false;
  }
  return true;
#endif
}

bool launch_update_helper(const std::string& script, std::string* error) {
#if defined(_WIN32)
  return launch_detached("cmd.exe", {"/c", script}, error);
#else
  // A portable build is a Windows-only shape, so this call is a caller bug on
  // every other host. Say that instead of exec'ing a cmd.exe that is not
  // installed and turning the reason into an opaque "could not launch".
  (void)script;
  if (error != nullptr) *error = "portable updates are Windows-only";
  return false;
#endif
}

bool replace_process(const std::string& executable) {
#if defined(_WIN32)
  // Windows has no exec; the caller falls back to launching a detached copy.
  (void)executable;
  return false;
#else
  if (executable.empty()) return false;
  char* argv[] = {const_cast<char*>(executable.c_str()), nullptr};
  ::execv(executable.c_str(), argv);
  return false;
#endif
}

std::string parent_process_name(long pid) {
  if (pid <= 0) return std::string();
#if defined(_WIN32)
  HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                               static_cast<DWORD>(pid));
  if (process == nullptr) return std::string();
  wchar_t buffer[32768] = {};
  DWORD length = static_cast<DWORD>(sizeof(buffer) / sizeof(buffer[0]));
  std::string out;
  if (QueryFullProcessImageNameW(process, 0, buffer, &length)) {
    const std::wstring full(buffer, length);
    const std::size_t slash = full.find_last_of(L"/\\");
    const std::wstring base =
        slash == std::wstring::npos ? full : full.substr(slash + 1);
    const int needed = WideCharToMultiByte(CP_UTF8, 0, base.c_str(), -1,
                                           nullptr, 0, nullptr, nullptr);
    if (needed > 1) {
      out.resize(static_cast<std::size_t>(needed - 1));
      WideCharToMultiByte(CP_UTF8, 0, base.c_str(), -1, out.data(), needed,
                          nullptr, nullptr);
    }
  }
  CloseHandle(process);
  return out;
#elif defined(__linux__)
  // The kernel keeps the thread name (executable base name, truncated to 15
  // bytes) for every pid, so no privilege is needed to read this one.
  std::ifstream in("/proc/" + std::to_string(pid) + "/comm");
  std::string name;
  if (!std::getline(in, name)) return std::string();
  return name;
#else
  (void)pid;
  return std::string();
#endif
}

}  // namespace molink::platform
