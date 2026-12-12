#pragma once

#include <functional>
#include <string>

namespace molink::wayland {

/// Why a portal start failed, in the categories /healthz reports.
///
/// A denial and an occupied portal both surface as "the portal rejected the
/// request"; a patrol script cannot act on that. Each category has a stable
/// token that is embedded verbatim in the error text, so it reaches the
/// startup log and `capture_note` without a second field to keep in sync.
enum class portal_failure {
  none,
  /// The user answered the sharing dialog with "deny".
  not_authorized,
  /// CreateSession was rejected twice: the portal still holds a session left
  /// behind by an earlier process that never got to Close it.
  session_busy,
  /// Anything else: no bus, a timeout, an unexpected portal error.
  other,
};

/// Stable tag embedded in the error: "portal-not-authorized",
/// "portal-session-busy" or "portal-error". Never empty.
const char* portal_failure_token(portal_failure reason);

/// Picks the category back out of a token-prefixed error, so a caller that
/// only kept the text can still act on it. Returns `other` when no known
/// token is present.
portal_failure classify_portal_failure(const std::string& error);

/// How long to leave the portal alone between the two CreateSession attempts.
/// Long enough for the frontend to drop the previous session object, short
/// enough that startup stays interactive.
inline constexpr int kCreateSessionRetryDelayMs = 300;

/// The portal calls a start needs, split out so a test can drive the retry
/// logic without a D-Bus daemon or a compositor.
struct portal_session_ops {
  std::function<bool(std::string&)> create_session;
  std::function<bool(std::string&)> select_devices;
  std::function<bool(std::string&)> select_sources;
  std::function<bool(std::string&)> start_session;
  /// Closes whatever session handle the caller currently holds. Safe (and
  /// cheap) when there is none.
  std::function<void()> close_session;
};

struct portal_start_result {
  bool started = false;
  portal_failure failure = portal_failure::none;
  /// The error for the caller, prefixed with the failure token and the
  /// failing step, e.g. "portal-session-busy: CreateSession failed: ...".
  std::string error;
  /// 1 normally, 2 when CreateSession had to be retried.
  int create_attempts = 0;
};

/// Runs CreateSession → SelectDevices → SelectSources → Start.
///
/// When the portal rejects CreateSession, whatever handle the caller knows is
/// closed, `wait_ms(kCreateSessionRetryDelayMs)` runs, and CreateSession is
/// tried exactly once more: a portal that has not finished releasing the
/// previous process's session rejects the first call but can accept the
/// second. A second rejection is reported as `portal_failure::session_busy`
/// with that reason spelled out in `error`. Any failed step closes the
/// session, so a half-built session never outlives the attempt that made it.
portal_start_result start_portal_session(
    const portal_session_ops& ops,
    const std::function<void(int)>& wait_ms = nullptr);

}  // namespace molink::wayland
