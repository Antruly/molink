#include "platform/process_memory.h"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <psapi.h>

namespace molink::platform {

uint64_t process_rss_bytes() {
  PROCESS_MEMORY_COUNTERS_EX counters = {};
  counters.cb = sizeof(counters);
  // psapi.h maps this to K32GetProcessMemoryInfo (kernel32), so no import
  // library is added just for the stat panel.
  if (!GetProcessMemoryInfo(GetCurrentProcess(),
                            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(
                                &counters),
                            sizeof(counters))) {
    return 0;
  }
  return static_cast<uint64_t>(counters.WorkingSetSize);
}

}  // namespace molink::platform

#elif defined(__APPLE__)

#include <mach/mach.h>

namespace molink::platform {

uint64_t process_rss_bytes() {
  mach_task_basic_info info = {};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) {
    return 0;
  }
  return static_cast<uint64_t>(info.resident_size);
}

}  // namespace molink::platform

#else

#include <unistd.h>

#include <cstdio>

namespace molink::platform {

uint64_t process_rss_bytes() {
  // statm: size resident shared text lib data dt (pages). Only the resident
  // field is needed; the rest is left to whatever else reads the file.
  std::FILE* file = std::fopen("/proc/self/statm", "r");
  if (file == nullptr) return 0;
  unsigned long size = 0;
  unsigned long resident = 0;
  const int fields = std::fscanf(file, "%lu %lu", &size, &resident);
  std::fclose(file);
  if (fields != 2) return 0;
  const long page = sysconf(_SC_PAGESIZE);
  if (page <= 0) return 0;
  return static_cast<uint64_t>(resident) * static_cast<uint64_t>(page);
}

}  // namespace molink::platform

#endif
