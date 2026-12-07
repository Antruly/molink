// Secure-desktop follow contract. No framework: the debounce rule is what
// keeps a lock screen from flapping the capture source, and it used to live
// inline in a detached thread where no test could reach it.
//
// The cases below are the ones the inline loop was tuned for: a change never
// acts on its first sample, a flicker resets the candidate, entering costs
// two agreeing samples and leaving six, and a failed rebuild retries without
// losing the current desktop.
#include <cstdio>
#include <string>

#include "platform/secure_desktop_watch.h"

namespace {

int g_checks = 0;
int g_failures = 0;

void expect(bool ok, const std::string& what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
  }
}

using molink::platform::secure_desktop_follow;

/// Feeds `sample` until a switch is requested; fails the check when none
/// arrives within `limit` samples, and reports how many samples it took.
secure_desktop_follow::step feed_until_switch(secure_desktop_follow& follow,
                                              bool sample, int limit, int& fed,
                                              const std::string& what) {
  for (int i = 0; i < limit; ++i) {
    const secure_desktop_follow::step step = follow.feed(sample);
    ++fed;
    if (step.switch_to) return step;
  }
  expect(false, what);
  return {};
}

}  // namespace

int main() {
  using molink::platform::follow_secure_desktop;
  using molink::platform::secure_desktop_supported;

  // Non-Windows builds compile the watcher to a no-op, so the entry point
  // must refuse to start rather than spin a thread for a state that cannot
  // happen (and the caller must be able to tell, to skip the extra source).
  if (!secure_desktop_supported()) {
    bool probed = false;
    const bool started = follow_secure_desktop(
        [&probed] {
          probed = true;
          return false;
        },
        [](bool) { return true; }, [](int) {}, false);
    expect(!started, "a platform without a secure desktop starts no watcher");
    expect(!probed, "the probe is never called when no watcher starts");
  }

  // Steady on the normal desktop: nothing to do, and the stream is not
  // forced from here (only the secure desktop needs that).
  {
    secure_desktop_follow follow(false);
    for (int i = 0; i < 20; ++i) {
      const secure_desktop_follow::step step = follow.feed(false);
      expect(!step.switch_to, "the normal desktop never asks for a switch");
      expect(step.hold_stream_ms == 0,
             "the normal desktop does not force the stream");
    }
    expect(!follow.secure(), "the state stays on the normal desktop");
  }

  // Entering: the first changed sample only takes the candidate, the second
  // asks for the switch. Acting on one sample swapped to a source that could
  // not see the secure desktop and the tiles went black.
  {
    secure_desktop_follow follow(false);
    const secure_desktop_follow::step first = follow.feed(true);
    expect(!first.switch_to, "the first secure sample does not switch");
    expect(!follow.secure(), "the state waits for an actual switch");
    int fed = 1;  // the sample above already counted
    const secure_desktop_follow::step step = feed_until_switch(
        follow, true, 5, fed, "entering the secure desktop switches");
    expect(fed == 2, "entering takes two samples (got " + std::to_string(fed) +
                         ")");
    expect(step.secure, "the requested switch targets the secure desktop");
    expect(!follow.secure(),
           "the state waits for the switch result before changing");
    follow.switched(true);
    expect(follow.secure(), "a successful switch moves to the secure desktop");
    const secure_desktop_follow::step held = follow.feed(true);
    expect(held.hold_stream_ms == 2500,
           "a secure desktop re-arms the 2500 ms stream window");
    expect(!held.switch_to, "a stable secure desktop asks for no switch");
  }

  // A flicker must not move the source: the logon UI hands over a Default
  // sample for a moment while it starts.
  {
    secure_desktop_follow follow(true);
    const secure_desktop_follow::step one = follow.feed(false);
    expect(!one.switch_to, "leaving on the first sample is refused");
    const secure_desktop_follow::step back = follow.feed(true);
    expect(!back.switch_to, "a flicker back resets the leaving candidate");
    expect(follow.secure(), "the state is still the secure desktop");
    // The reset must cost the full count again, not resume where it left off.
    int fed = 0;
    feed_until_switch(follow, false, 10, fed,
                      "the leaving count restarts from zero");
    expect(fed == 6, "the interrupted count restarts at six (got " +
                         std::to_string(fed) + ")");
  }

  // Leaving needs six agreeing samples with nothing in between.
  {
    secure_desktop_follow follow(true);
    for (int i = 0; i < 5; ++i) {
      expect(!follow.feed(false).switch_to,
             "the first five leaving samples do not switch");
    }
    const secure_desktop_follow::step step = follow.feed(false);
    expect(step.switch_to, "the sixth leaving sample switches");
    expect(!step.secure, "the requested switch targets the normal desktop");
    follow.switched(true);
    expect(!follow.secure(), "a successful switch leaves the secure desktop");
    // Back on the normal desktop nothing forces the stream any more.
    expect(follow.feed(false).hold_stream_ms == 0,
           "the stream window is not renewed after leaving");
  }

  // A failed rebuild keeps the current desktop and retries on the next
  // sample instead of pretending the switch happened.
  {
    secure_desktop_follow follow(false);
    int fed = 0;
    feed_until_switch(follow, true, 5, fed, "the secure desktop is requested");
    follow.switched(false);
    expect(!follow.secure(), "a failed switch does not change the state");
    const secure_desktop_follow::step retry = follow.feed(true);
    expect(retry.switch_to, "the next sample retries the switch");
    follow.switched(true);
    expect(follow.secure(), "the retry lands on the secure desktop");
  }

  // A session that starts on the secure desktop (the console was locked while
  // the host was starting) holds the stream from the first sample instead of
  // waiting for a switch that will never come.
  {
    secure_desktop_follow follow(true);
    const secure_desktop_follow::step step = follow.feed(true);
    expect(!step.switch_to, "starting secure needs no switch");
    expect(step.hold_stream_ms == 2500,
           "starting secure holds the stream from the first sample");
  }

  if (g_failures != 0) {
    std::fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("secure_desktop_watch: %d checks, 0 failures\n", g_checks);
  return 0;
}
