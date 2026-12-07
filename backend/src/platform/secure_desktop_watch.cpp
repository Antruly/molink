#include "platform/secure_desktop_watch.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace molink::platform {

secure_desktop_follow::step secure_desktop_follow::feed(bool secure_sample) {
  step out;
  if (secure_sample == secure_) {
    // Keep the forced-stream window alive for as long as the desktop is
    // secure: a one-shot request expired mid-login and the picture fell back
    // to tiles.
    if (secure_) out.hold_stream_ms = 2500;
    candidate_ = secure_;
    candidate_seen_ = 0;
    return out;
  }
  if (secure_sample != candidate_) {
    candidate_ = secure_sample;
    candidate_seen_ = 1;
    return out;
  }
  // Asymmetric: enter the secure desktop quickly (a lock should show up at
  // once) but leave it slowly. Dismissing the lock screen hands the input
  // desktop a Default for a moment while the logon UI starts; a short window
  // swapped sources there and the picture fell back to tiles on the invisible
  // desktop.
  const int needed = secure_sample ? 1 : 6;
  if (++candidate_seen_ < needed) return out;
  candidate_seen_ = 0;
  out.switch_to = true;
  out.secure = secure_sample;
  return out;
}

void secure_desktop_follow::switched(bool ok) {
  if (!ok) return;  // stay on the current source; the next sample retries
  secure_ = candidate_;
}

bool follow_secure_desktop(const std::function<bool()>& probe,
                           const std::function<bool(bool)>& switch_to,
                           const std::function<void(int)>& request_stream,
                           bool secure_now, int interval_ms) {
#if defined(_WIN32)
  if (!probe || !switch_to) return false;
  std::thread([probe, switch_to, request_stream, secure_now,
               interval_ms] {
    secure_desktop_follow follow(secure_now);
    while (true) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
      const secure_desktop_follow::step step = follow.feed(probe());
      if (step.hold_stream_ms > 0 && request_stream) {
        request_stream(step.hold_stream_ms);
      }
      if (!step.switch_to) continue;
      const bool switched = switch_to(step.secure);
      follow.switched(switched);
      if (!switched) continue;
      // The secure desktop (and the few seconds after leaving it) always
      // means the stream: its helper capture cannot keep up with tiles, and
      // the movement rule would keep a static screen on them while the logon
      // desktop is dismissed.
      if (request_stream) request_stream(step.secure ? 10000 : 5000);
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr, "host: desktop switched (secure=%d)\n",
                     step.secure ? 1 : 0);
      }
    }
  }).detach();
  return true;
#else
  // No lock/UAC desktop to follow: input and capture both stay on the single
  // desktop, so there is nothing to switch to and no thread to start.
  (void)probe;
  (void)switch_to;
  (void)request_stream;
  (void)secure_now;
  (void)interval_ms;
  return false;
#endif
}

}  // namespace molink::platform
