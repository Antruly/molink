#pragma once

// Internal contract between the platform-neutral service facade
// (`service_control.cpp`) and the per-OS backends. Each backend owns the
// system service calls: the Windows LocalSystem helper reached through the
// Service Control Manager, the Linux systemd user unit, or the "not
// available" no-op on every other host. This is the only place platform
// services are spelled out, so `service_control.cpp` carries no #if.

#include <string>

#include "service_control.h"

namespace molink::platform {

service_status_info query_session_service();
bool running_in_console_session();
bool start_session_service(std::string& err);
bool stop_session_service(std::string& err);
bool restart_session_service(std::string& err);
bool send_secure_attention(std::string& err);
bool install_session_service(std::string& err);
bool uninstall_session_service(std::string& err);

}  // namespace molink::platform
