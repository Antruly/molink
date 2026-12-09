#include "platform/process_cpu.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

namespace molink::platform {
namespace {

// FILETIME counts 100 ns intervals; 10 of them make a microsecond.
uint64_t to_micros(const FILETIME& time) {
  ULARGE_INTEGER value;
  value.LowPart = time.dwLowDateTime;
  value.HighPart = time.dwHighDateTime;
  return static_cast<uint64_t>(value.QuadPart / 10ull);
}

}  // namespace

uint64_t process_cpu_micros() {
  FILETIME creation = {};
  FILETIME exit = {};
  FILETIME kernel = {};
  FILETIME user = {};
  if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel,
                       &user)) {
    return 0;
  }
  return to_micros(kernel) + to_micros(user);
}

}  // namespace molink::platform

#elif defined(__APPLE__)

#include <mach/mach.h>

namespace molink::platform {

uint64_t process_cpu_micros() {
  mach_task_basic_info info = {};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  const uint64_t user =
      static_cast<uint64_t>(info.user_time.seconds) * 1000000ull +
      static_cast<uint64_t>(info.user_time.microseconds);
  const uint64_t system =
      static_cast<uint64_t>(info.system_time.seconds) * 1000000ull +
      static_cast<uint64_t>(info.system_time.microseconds);
  return user + system;
}

}  // namespace molink::platform

#else

#include <unistd.h>

#include <cstdio>

namespace molink::platform {

uint64_t process_cpu_micros() {
  // /proc/self/stat: the command name is field 2 and may itself contain
  // spaces and parentheses, so parsing starts after the last ')'. Fields 14
  // and 15 are utime and stime in clock ticks; everything before them is
  // skipped by type (state is a char, the rest integers).
  std::FILE* file = std::fopen("/proc/self/stat", "r");
  if (file == nullptr) return 0;
  char line[1024];
  const char* text = std::fgets(line, sizeof(line), file);
  std::fclose(file);
  if (text == nullptr) return 0;
  const char* close = nullptr;
  for (const char* p = line; *p != '\0'; ++p) {
    if (*p == ')') close = p;
  }
  if (close == nullptr) return 0;
  unsigned long long utime = 0;
  unsigned long long stime = 0;
  const int fields = std::sscanf(
      close + 1,
      // state, ppid, pgrp, session, tty_nr, tpgid(-1 on a daemon), flags,
      // minflt, cminflt, majflt, cmajflt, then utime and stime.
      " %*c %*d %*d %*d %*d %*d %*lu %*lu %*lu %*lu %*lu %llu %llu",
      &utime, &stime);
  if (fields != 2) return 0;
  const long ticks_per_second = sysconf(_SC_CLK_TCK);
  if (ticks_per_second <= 0) return 0;
  const unsigned long long ticks = utime + stime;
  return ticks * 1000000ull / static_cast<unsigned long long>(ticks_per_second);
}

}  // namespace molink::platform

#endif
