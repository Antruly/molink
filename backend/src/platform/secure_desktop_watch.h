#pragma once

#include <functional>

namespace molink::platform {

/// Decides when a desktop change has been stable long enough to follow.
///
/// The lock screen and the logon UI pass through states where the desktop
/// briefly looks like the other one, so a single sample is not a decision:
/// entering the secure desktop takes two agreeing samples (0.5-1 s, quick
/// enough that a lock shows up at once), leaving it takes six (dismissing the
/// lock hands the input desktop a Default for a moment). The rule itself
/// is platform-neutral and lives here so it can be driven by a test without a
/// display server; the polling loop that feeds it is in
/// secure_desktop_watch.cpp.
///
/// The caller performs the switch and reports the result with switched(), so
/// a failed rebuild keeps the current desktop instead of inventing a state.
class secure_desktop_follow {
 public:
  /// One decision for one sample. `hold_stream_ms` re-arms the forced-stream
  /// window while the secure desktop is up; `switch_to` asks the caller to
  /// rebuild the capture source for `secure`; `secure` is the target state.
  struct step {
    int hold_stream_ms = 0;
    bool switch_to = false;
    bool secure = false;
  };

  explicit secure_desktop_follow(bool secure_now) : secure_(secure_now),
                                                    candidate_(secure_now) {}

  /// Feeds one sample of "is the secure desktop in front".
  step feed(bool secure_sample);

  /// Reports whether the switch requested by the last step succeeded. A
  /// failed switch leaves the current state untouched so the next sample
  /// retries; the caller keeps showing the picture it already had.
  void switched(bool ok);

  bool secure() const { return secure_; }

 private:
  bool secure_;
  bool candidate_;
  int candidate_seen_ = 0;
};

/// Polls the desktop every 500 ms and follows it, so the picture keeps
/// working where input already does: DXGI cannot capture the lock or a UAC
/// prompt, the SYSTEM helper can.
///
/// @param probe       one sample: true when the secure desktop is in front.
///                    It must not block longer than the poll interval.
/// @param switch_to   rebuild the capture source for the given desktop;
///                    false keeps the current one.
/// @param request_stream force the stream for this many milliseconds.
/// @param secure_now  the desktop the first source was built for.
/// @param interval_ms poll interval, 500 ms in production.
/// @return false when this platform has no secure desktop to follow (Linux,
///         macOS), so the caller never builds a switching source or starts a
///         thread for a state that cannot happen. Nothing is started then.
bool follow_secure_desktop(const std::function<bool()>& probe,
                           const std::function<bool(bool)>& switch_to,
                           const std::function<void(int)>& request_stream,
                           bool secure_now, int interval_ms = 500);

/// Whether follow_secure_desktop() can start on this platform.
constexpr bool secure_desktop_supported() {
#if defined(_WIN32)
  return true;
#else
  return false;
#endif
}

}  // namespace molink::platform
