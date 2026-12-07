// Platform-neutral facade over the "start moLink at login / as a system
// service" feature. The orchestration lives in the per-OS backend
// (`platform/service_windows.cpp`, `platform/service_linux.cpp`, or the
// no-op `platform/service_other.cpp`); only the path staleness rule and the
// public forwarding below are shared, and neither contains a platform branch.

#include "service_control.h"

#include <string>

#include "platform/service_backend.h"

namespace molink {
namespace {

/// Registry ImagePath values are sometimes quoted, and Windows paths compare
/// case-insensitively. Normalise both sides so the staleness rule does not
/// trip over `"C:\..."` or a different drive-letter case.
std::string normalized_service_path(std::string path) {
  while (!path.empty() && (path.front() == '"' || path.front() == ' ')) {
    path.erase(path.begin());
  }
  while (!path.empty() &&
         (path.back() == '"' || path.back() == ' ' || path.back() == '\t')) {
    path.pop_back();
  }
  for (char& c : path) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (c == '/') c = '\\';
  }
  return path;
}

}  // namespace

bool service_status_is_stale(const std::string& registered,
                             const std::string& expected,
                             bool registered_exists) {
  const std::string wanted = normalized_service_path(expected);
  if (wanted.empty()) return false;
  const std::string actual = normalized_service_path(registered);
  if (actual.empty()) return true;
  if (actual != wanted) return true;
  return !registered_exists;
}

service_status_info query_session_service() {
  return platform::query_session_service();
}

bool running_in_console_session() {
  return platform::running_in_console_session();
}

bool start_session_service(std::string& err) {
  return platform::start_session_service(err);
}

bool stop_session_service(std::string& err) {
  return platform::stop_session_service(err);
}

bool restart_session_service(std::string& err) {
  return platform::restart_session_service(err);
}

bool send_secure_attention(std::string& err) {
  return platform::send_secure_attention(err);
}

bool install_session_service(std::string& err) {
  return platform::install_session_service(err);
}

bool uninstall_session_service(std::string& err) {
  return platform::uninstall_session_service(err);
}

}  // namespace molink
