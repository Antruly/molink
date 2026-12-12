#include "wayland/portal_session.h"

#include <chrono>
#include <thread>

namespace molink::wayland {
namespace {

constexpr const char* kNotAuthorizedToken = "portal-not-authorized";
constexpr const char* kSessionBusyToken = "portal-session-busy";
constexpr const char* kOtherToken = "portal-error";

/// The explanation the retry exists to add. A rejected CreateSession is the
/// only failure that leaves the next process broken in the same way, so it is
/// worth naming the manual fix in the message itself.
constexpr const char* kBusyDetail =
    "the portal is still holding a session from an earlier process that did "
    "not release it; restart the portal backend (for example systemctl --user "
    "restart xdg-desktop-portal-gnome) if it does not recover";

bool mentions_cancel(const std::string& error) {
  return error.find("cancel") != std::string::npos ||
         error.find("Cancel") != std::string::npos;
}

/// A failed step closes the session it made. A portal that keeps the session
/// alive after a rejection is exactly what makes the *next* process's
/// CreateSession fail, so this is not best-effort cleanup: it is the half of
/// the recovery that keeps the next start working.
void mark_failed(const portal_session_ops& ops, const char* token,
                 const std::string& step, const std::string& err,
                 portal_failure failure, portal_start_result& result) {
  result.started = false;
  result.failure = failure;
  result.error = std::string(token) + ": " + step + " failed: " + err;
  if (ops.close_session) ops.close_session();
}

}  // namespace

const char* portal_failure_token(portal_failure reason) {
  switch (reason) {
    case portal_failure::not_authorized:
      return kNotAuthorizedToken;
    case portal_failure::session_busy:
      return kSessionBusyToken;
    case portal_failure::other:
    case portal_failure::none:
      break;
  }
  return kOtherToken;
}

portal_failure classify_portal_failure(const std::string& error) {
  if (error.find(kNotAuthorizedToken) != std::string::npos) {
    return portal_failure::not_authorized;
  }
  if (error.find(kSessionBusyToken) != std::string::npos) {
    return portal_failure::session_busy;
  }
  return portal_failure::other;
}

portal_start_result start_portal_session(
    const portal_session_ops& ops,
    const std::function<void(int)>& wait_ms) {
  portal_start_result result;
  const auto wait = [&wait_ms](int milliseconds) {
    if (wait_ms) {
      wait_ms(milliseconds);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
  };

  std::string err;
  ++result.create_attempts;
  bool ok = ops.create_session && ops.create_session(err);
  if (!ok) {
    // The previous process's session can still be registered for a moment
    // after it died: its socket close and the portal's cleanup race with this
    // start. Releasing the handle this process knows about and pausing once
    // turns that race into a successful start instead of a silent XWayland
    // fallback. This is done exactly once; a portal that rejects both calls is
    // reported instead of hammered.
    if (ops.close_session) ops.close_session();
    wait(kCreateSessionRetryDelayMs);
    err.clear();
    ++result.create_attempts;
    ok = ops.create_session && ops.create_session(err);
    if (!ok) {
      err = std::string(kBusyDetail) + " (last error: " + err + ")";
      mark_failed(ops, kSessionBusyToken, "CreateSession", err,
                  portal_failure::session_busy, result);
      return result;
    }
  }

  const char* step = "SelectDevices";
  if (ok) ok = ops.select_devices && ops.select_devices(err);
  if (ok) step = "SelectSources", ok = ops.select_sources && ops.select_sources(err);
  if (ok) step = "Start", ok = ops.start_session && ops.start_session(err);
  if (!ok) {
    // The user pressing "deny" is the one failure a restart cannot fix; a
    // patrol script has to tell it from a broken portal. Every step reports a
    // cancellation with that word in it.
    mark_failed(ops, mentions_cancel(err) ? kNotAuthorizedToken : kOtherToken,
                step, err,
                mentions_cancel(err) ? portal_failure::not_authorized
                                     : portal_failure::other,
                result);
    return result;
  }

  result.started = true;
  return result;
}

}  // namespace molink::wayland
