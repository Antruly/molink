// Crash-report entry points. Each platform half lives next to the other
// platform implementations (platform/crash_dump_windows.cpp and
// platform/crash_dump_posix.cpp), so this file has no platform branches.

#include "crash_dump.h"

#include "platform/crash_backend.h"

namespace molink {

void install_crash_handlers(const std::string& config_dir,
                            const std::string& diag_file) {
  platform::crash_backend::install(config_dir, diag_file);
}

void set_crash_diag_file(const std::string& path) {
  platform::crash_backend::set_diag_file(path);
}

}  // namespace molink
