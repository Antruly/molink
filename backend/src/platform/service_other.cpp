// Hosts with neither a Windows LocalSystem helper nor a systemd user unit
// (macOS, Android, BSD) still answer the service API: every query reports
// "not available" and every action fails with an explanation, so the shell can
// render one code path instead of compiling the panel out.

#if !defined(_WIN32) && !defined(__linux__)

#include "platform/service_backend.h"

#include <string>

namespace molink::platform {
namespace {

bool unavailable(std::string& err) {
  err = "this platform has no moLink service helper";
  return false;
}

}  // namespace

bool running_in_console_session() { return false; }

service_status_info query_session_service() { return service_status_info{}; }

bool start_session_service(std::string& err) { return unavailable(err); }

bool stop_session_service(std::string& err) { return unavailable(err); }

bool restart_session_service(std::string& err) { return unavailable(err); }

bool send_secure_attention(std::string& err) { return unavailable(err); }

bool install_session_service(std::string& err) { return unavailable(err); }

bool uninstall_session_service(std::string& err) { return unavailable(err); }

}  // namespace molink::platform

#endif  // no Windows service, no systemd
