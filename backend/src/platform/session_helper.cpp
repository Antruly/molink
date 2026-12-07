#include "platform/session_helper.h"

#if defined(_WIN32)
#include "service_control.h"
#endif

namespace molink::platform {
namespace {

/// The error sink a caller may pass as nullptr. Declared once so the Windows
/// branch below reads the same on every path.
std::string& error_sink(std::string* error, std::string& fallback) {
  return error != nullptr ? *error : fallback;
}

}  // namespace

session_helper_action session_helper_step(bool owns, bool desired) {
  if (!owns) return session_helper_action::none;
  return desired ? session_helper_action::start : session_helper_action::stop;
}

bool owns_session_helper() {
#if defined(_WIN32)
  return true;
#else
  return false;
#endif
}

void sync_session_helper(bool desired, std::string* error) {
#if defined(_WIN32)
  std::string fallback;
  std::string& err = error_sink(error, fallback);
  if (session_helper_step(owns_session_helper(), desired) ==
      session_helper_action::start) {
    start_session_service(err);
  } else {
    stop_session_service(err);
  }
#else
  (void)desired;
  (void)error;
#endif
}

void release_session_helper(std::string* error) {
#if defined(_WIN32)
  std::string fallback;
  stop_session_service(error_sink(error, fallback));
#else
  (void)error;
#endif
}

}  // namespace molink::platform
