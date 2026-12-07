#include "platform/session_helper.h"

#if defined(_WIN32)
#include "service_control.h"
#endif

namespace molink::platform {
#if defined(_WIN32)
namespace {

/// The error sink a caller may pass as nullptr. Only the Windows branch has a
/// call that can fail, so this helper exists there only.
std::string& error_sink(std::string* error, std::string& fallback) {
  return error != nullptr ? *error : fallback;
}

}  // namespace
#endif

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
  } else if (query_session_service().installed) {
    // A host without the optional helper has nothing to stop, and asking
    // anyway answered "service is not installed" -- a warning on every start
    // of an install that never had the helper.
    stop_session_service(err);
  }
#else
  (void)desired;
  (void)error;
#endif
}

void release_session_helper(std::string* error) {
#if defined(_WIN32)
  if (!query_session_service().installed) return;
  std::string fallback;
  stop_session_service(error_sink(error, fallback));
#else
  (void)error;
#endif
}

}  // namespace molink::platform
