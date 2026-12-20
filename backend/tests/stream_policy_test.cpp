#include <cstdio>

#include "capture/stream_policy.h"

namespace {
int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_enters_after_enter_dwell() {
  molink::stream_policy policy;
  expect(!policy.note(0.30, 0), "the first moving frame only starts the clock");
  expect(!policy.note(0.30, 499), "just under the dwell is not enough");
  expect(policy.note(0.30, 500), "500 ms of averaged movement enters the stream");
  expect(policy.streaming, "the policy is streaming");
  expect(policy.armed, "movement keeps the encoder armed");
  expect(policy.epoch() == 1, "the switch bumped stream_epoch_id");
}

void test_still_screen_never_enters() {
  molink::stream_policy policy;
  for (uint64_t t = 0; t < 5000; t += 200) {
    expect(!policy.note(0.05, t), "a mostly still screen stays on tiles");
  }
  expect(!policy.streaming, "no stream on a still screen");
  expect(!policy.armed, "a still screen is not armed");
  expect(policy.epoch() == 0, "no epoch change without a switch");
}

void test_short_burst_does_not_enter() {
  molink::stream_policy policy;
  // One high frame, then a minute fraction. The 500 ms window drains the spike
  // long before the enter dwell expires.
  policy.note(0.50, 0);
  for (uint64_t t = 50; t <= 2000; t += 50) {
    expect(!policy.note(0.01, t), "a short burst does not enter the stream");
  }
  expect(!policy.streaming, "mode unchanged after the burst");
  expect(policy.epoch() == 0, "a rejected burst does not bump the epoch");
}

void test_stream_mode_never_leaves_on_still() {
  // "仅使用视频流": once the stream is forced on, a still picture (moving=0)
  // must not hand the picture back to tiles.
  molink::stream_policy policy;
  expect(policy.force(true, 0), "stream mode enters the stream");
  expect(policy.streaming, "streaming");
  for (uint64_t t = 100; t <= 10000; t += 100) {
    expect(!policy.note(0.0, t), "stream mode ignores a still picture");
  }
  expect(policy.streaming, "stream mode stays streaming at moving=0");
  expect(policy.epoch() == 1, "no switch happened after entering");
}

void test_auto_mode_stays_streaming_after_entry() {
  // Auto still enters on movement, but once the stream is on a still screen
  // does not send it back to tiles.
  molink::stream_policy policy;
  policy.note(0.40, 0);
  policy.note(0.40, 500);  // enters
  expect(policy.streaming, "auto entered the stream after the enter dwell");
  for (uint64_t t = 600; t <= 12000; t += 100) {
    expect(!policy.note(0.0, t),
           "auto does not drop to tiles when the picture goes still");
  }
  expect(policy.streaming, "auto stays streaming at moving=0");
  expect(policy.epoch() == 1, "staying streaming does not bump the epoch");
}

void test_tiles_mode_never_enters() {
  // Tiles mode (or a viewer set with no decodable codec) feeds the policy
  // with allow_switch=false: movement never enters the stream.
  molink::stream_policy policy;
  expect(policy.stay_streaming, "auto/stream default keeps an active stream");
  for (uint64_t t = 0; t <= 5000; t += 100) {
    expect(!policy.note(0.60, t, /*allow_switch=*/false),
           "tiles mode ignores movement");
  }
  expect(!policy.streaming, "tiles mode stays on tiles");
  expect(policy.epoch() == 0, "tiles mode never bumps the epoch");
}

void test_legacy_exit_hysteresis_still_available() {
  // stay_streaming=false restores the old still-screen exit for callers that
  // explicitly ask for it (the capture keeps the default on).
  molink::stream_policy policy;
  policy.stay_streaming = false;
  policy.note(0.40, 0);
  policy.note(0.40, 500);  // enters
  expect(policy.streaming, "streaming after the enter dwell");
  uint64_t switched_at = 0;
  for (uint64_t t = 600; t <= 4000; t += 100) {
    if (policy.note(0.0, t)) {
      switched_at = t;
      break;
    }
  }
  expect(switched_at != 0, "the opt-out still leaves the stream");
  expect(switched_at >= 3000 && switched_at <= 3500,
         "the exit waited for the 2.5 s dwell");
  expect(!policy.streaming, "back on tiles with the opt-out");
  expect(policy.epoch() == 2, "the exit bumped stream_epoch_id too");
}

void test_hysteresis_keeps_the_stream() {
  molink::stream_policy policy;
  policy.note(0.40, 0);
  policy.note(0.40, 500);
  expect(policy.streaming, "entered the stream");
  // Between the exit (9 %) and enter (15 %) thresholds: no edge to oscillate
  // on. The old single-threshold policy switched back and forth here.
  for (uint64_t t = 600; t <= 10000; t += 100) {
    expect(!policy.note(0.12, t), "the hysteresis band keeps the mode");
  }
  expect(policy.streaming, "still streaming inside the hysteresis band");
}

void test_movement_resets_the_exit_clock() {
  molink::stream_policy policy;
  policy.stay_streaming = false;
  policy.note(0.40, 0);
  policy.note(0.40, 500);
  for (uint64_t t = 600; t <= 3000; t += 100) {
    policy.note(0.0, t);  // starts the exit clock
  }
  expect(!policy.note(0.60, 3100), "movement restarts the exit clock");
  expect(policy.streaming, "still streaming after a fresh movement");
  for (uint64_t t = 3200; t < 6200; t += 100) {
    expect(!policy.note(0.0, t), "the 2.5 s still window restarts");
  }
  expect(policy.note(0.0, 6200), "2.5 quiet seconds after the last movement");
}

void test_cooldown_blocks_an_immediate_switch_back() {
  molink::stream_policy policy;
  policy.stay_streaming = false;
  policy.set_timing(500, 100, 100, 5000);
  policy.note(0.40, 0);
  expect(policy.note(0.40, 100), "enters quickly with a short dwell");
  // The exit dwell is satisfied 100 ms later, but the 5 s cooldown is not.
  for (uint64_t t = 200; t <= 5000; t += 100) {
    expect(!policy.note(0.01, t), "cooldown blocks the switch back");
  }
  expect(policy.note(0.01, 5100), "after the cooldown the exit is allowed");
}

void test_veto_drops_the_dwell() {
  molink::stream_policy policy;
  policy.stay_streaming = false;
  policy.note(0.40, 0);
  policy.note(0.40, 500);
  expect(policy.streaming, "entered the stream");
  // A drag or a backed-up send vetoes switching. The latches are dropped, so
  // the instant the veto lifts does not switch on a stale dwell.
  for (uint64_t t = 600; t <= 5000; t += 100) {
    expect(!policy.note(0.01, t, /*allow_switch=*/false),
           "a vetoed policy never switches");
  }
  expect(policy.streaming, "the veto keeps the current mode");
  expect(!policy.note(0.01, 5100), "the exit dwell restarts after the veto");
  expect(policy.note(0.01, 7600), "2.5 s after the veto the exit proceeds");
}

void test_slow_encoder_only_blocks_entering() {
  using molink::stream_switch_allowed;
  // A stream encoder over its budget must not be entered: the picture would
  // stutter. It must, however, be allowed to leave, because leaving is the
  // repair -- tiles do not pay the encoder cost. Vetoing both directions kept
  // a slow host streaming at a few frames per second forever.
  expect(!stream_switch_allowed(/*dragging=*/false, /*congested=*/false,
                                /*any_stream_codec=*/true,
                                /*streaming=*/false,
                                /*encoder_blocked=*/true),
         "a slow encoder keeps the policy out of the stream");
  expect(stream_switch_allowed(false, false, true, true, true),
         "a slow encoder must not pin an existing stream");
  expect(!stream_switch_allowed(true, false, true, true, false),
         "a drag vetoes every switch");
  expect(!stream_switch_allowed(false, true, true, true, false),
         "a refused send vetoes every switch");
  expect(!stream_switch_allowed(false, false, false, true, false),
         "no decodable codec vetoes every switch");
  expect(stream_switch_allowed(false, false, true, true, false),
         "a healthy streaming session may leave");
  expect(stream_switch_allowed(false, false, true, false, false),
         "a healthy idle session may enter");
}

void test_drag_veto_covers_the_whole_drag() {
  using molink::pointer_drag_active;
  // A held button keeps the veto even after the 300 ms move lease expired:
  // a pause in the middle of a drag must not restart the encoder.
  expect(pointer_drag_active(/*button_down=*/true, /*drag_until=*/900,
                             /*now=*/5000),
         "a held button vetoes with an expired move lease");
  // After the release the settle deadline takes over, then the veto ends.
  expect(pointer_drag_active(false, 1200, 1000),
         "the settle window after a release still vetoes");
  expect(!pointer_drag_active(false, 1000, 1000),
         "the veto ends at the settle deadline");
  expect(!pointer_drag_active(false, 900, 1000),
         "no button and no settle window is not a drag");
}

void test_force_and_rollback() {
  molink::stream_policy policy;
  expect(policy.force(true, 1000), "force enters the stream");
  expect(policy.streaming, "forced streaming");
  expect(policy.epoch() == 1, "force bumps the epoch");
  policy.rollback(1100);
  expect(!policy.streaming, "rollback returns to tiles");
  expect(policy.epoch() == 2, "rollback bumps the epoch");
  // A rollback is a switch for cooldown purposes: no immediate re-entry.
  policy.note(0.40, 1200);
  expect(!policy.note(0.40, 1800), "the cooldown applies after a rollback");
}

void test_force_respects_min_switch_interval() {
  molink::stream_policy policy;
  expect(policy.force(true, 0), "the first forced entry is allowed");
  policy.rollback(0);
  expect(policy.epoch() == 2, "force + rollback bumped the epoch twice");
  // A non-manual force cannot bump the epoch again inside the 500 ms floor,
  // even when the reason is the explicit stream mode.
  expect(!policy.force(true, 33), "33 ms after rollback force is refused");
  expect(!policy.force(true, 499), "just under 500 ms force is refused");
  expect(policy.epoch() == 2, "refused force does not bump the epoch");
  expect(policy.force(true, 500), "after 500 ms force may enter again");
  expect(policy.epoch() == 3, "the accepted force bumped the epoch once");
  // A manual mode/codec change bypasses the frequency guard.
  policy.rollback(510);
  expect(policy.force(true, 520, /*manual=*/true),
         "a manual override enters immediately");
  expect(policy.epoch() == 5, "manual force + rollback each bump the epoch");
}

void test_stream_force_allowed_respects_cooldown_and_latch() {
  using molink::stream_force_allowed;
  expect(!stream_force_allowed(/*streaming=*/true, false, false, false),
         "an existing stream is never re-forced");
  expect(!stream_force_allowed(false, /*in_cooldown=*/true, false, false),
         "cooldown blocks re-entry even for stream mode");
  expect(stream_force_allowed(false, true, false, /*manual=*/true),
         "a manual override bypasses the cooldown");
  expect(!stream_force_allowed(false, false,
                               /*encoder_unavailable_latched=*/true, false),
         "an encoder-less rollback latches the stream mode on tiles");
  expect(stream_force_allowed(false, false, true, /*manual=*/true),
         "a mode/codec change re-opens a latched stream");
}

void test_stream_always_no_force_rollback_storm() {
  using molink::stream_force_allowed;
  // 30 fps (33 ms steps) for 30 frames with stream_always=true, allowed set
  // empty. Case 1: the host has a buildable fallback encoder, so the first
  // frame enters the stream and stays there: epoch increases exactly once and
  // no rollback happens.
  {
    molink::stream_policy policy;
    bool latched = false;
    int rollbacks = 0;
    bool streaming = false;
    for (int frame = 0; frame < 30; ++frame) {
      const uint64_t now = static_cast<uint64_t>(frame) * 33;
      if (!stream_force_allowed(policy.streaming, policy.in_cooldown(now),
                                latched, false)) {
        continue;
      }
      if (policy.force(true, now)) streaming = true;
      // The host fallback encoder builds successfully: no rollback.
      if (streaming) {
        latched = false;
      }
    }
    expect(policy.streaming, "stream mode enters on the first frame");
    expect(rollbacks == 0, "no rollback with a buildable fallback encoder");
    expect(policy.epoch() == 1, "epoch increased exactly once over 30 frames");
  }

  // Case 2: no stream encoder can be built (make_stream_encoder fails for
  // every rung). One force -> rollback pair is allowed, then the stream mode
  // latches on tiles: no further epoch change over the remaining frames (and
  // over the next few seconds), instead of the old per-frame storm.
  {
    molink::stream_policy policy;
    bool latched = false;
    bool encoder_available = false;
    int rollbacks = 0;
    int force_attempts = 0;
    for (int frame = 0; frame < 30; ++frame) {
      const uint64_t now = static_cast<uint64_t>(frame) * 33;
      if (!stream_force_allowed(policy.streaming, policy.in_cooldown(now),
                                latched, false)) {
        continue;
      }
      ++force_attempts;
      policy.force(true, now);
      if (!encoder_available) {
        policy.rollback(now);
        ++rollbacks;
        latched = true;
      }
    }
    expect(force_attempts == 1, "only one force attempt across 30 frames");
    expect(rollbacks == 1, "only one rollback across 30 frames");
    const uint32_t epoch_after_failure = policy.epoch();
    for (int frame = 30; frame < 300; ++frame) {
      const uint64_t now = static_cast<uint64_t>(frame) * 33;
      if (stream_force_allowed(policy.streaming, policy.in_cooldown(now),
                               latched, false)) {
        ++force_attempts;
        policy.force(true, now);
        if (!encoder_available) {
          policy.rollback(now);
          ++rollbacks;
          latched = true;
        }
      }
    }
    expect(force_attempts == 1, "the latch stops retries over two seconds");
    expect(rollbacks == 1, "the latch keeps the rollback count at one");
    expect(policy.epoch() == epoch_after_failure,
           "the epoch does not move again while latched on tiles");

    // The supervisor's real codec plan arrives (allowed=true) and the host can
    // build an encoder: the config change clears the latch and the next frame
    // enters the stream with exactly one more epoch bump.
    latched = false;
    encoder_available = true;
    const uint64_t now = 300 * 33;
    expect(stream_force_allowed(policy.streaming, policy.in_cooldown(now),
                                latched, /*manual_override=*/true),
           "an allowed-set change re-opens the forced stream");
    expect(policy.force(true, now, /*manual=*/true),
           "the next frame enters the stream");
    expect(policy.streaming, "streaming after the plan arrives");
    expect(policy.epoch() == epoch_after_failure + 1,
           "entering the stream bumps the epoch exactly once more");
  }
}

void test_video_codec_choice() {
  using molink::stream_choice;
  // AV1 whenever every viewer can decode it: it compresses far better.
  expect(molink::choose_video_codec(true, true, true) == stream_choice::av1,
         "all viewers on AV1 choose AV1");
  expect(molink::choose_video_codec(true, true, false) == stream_choice::av1,
         "AV1 does not need the H.264 capability");
  // A viewer without AV1 still gets a stream when everyone can take H.264.
  expect(molink::choose_video_codec(false, true, true) ==
             stream_choice::h264,
         "AV1 switched off falls back to H.264");
  expect(molink::choose_video_codec(true, false, true) == stream_choice::h264,
         "one AV1-less viewer moves the stream to H.264");
  // Mixed decoders: nothing both can take.
  expect(molink::choose_video_codec(true, false, false) ==
             stream_choice::none,
         "viewers with no shared codec stay on tiles");
  expect(molink::choose_video_codec(false, false, false) ==
             stream_choice::none,
         "no decoder at all stays on tiles");
  // Without a hardware AV1 encoder, CPU AV1 is ranked behind every other
  // stream: a few frames per second reads as a frozen picture.
  expect(molink::choose_video_codec(true, true, true, true, true, false) ==
             stream_choice::vp9,
         "CPU-only AV1 yields to VP9");
  expect(molink::choose_video_codec(true, true, true, false, true, false) ==
             stream_choice::vp8,
         "CPU-only AV1 yields to VP8");
  expect(molink::choose_video_codec(true, true, true, false, false, false) ==
             stream_choice::h264,
         "CPU-only AV1 yields to H.264");
  expect(molink::choose_video_codec(true, true, false, false, false, false) ==
             stream_choice::av1,
         "CPU-only AV1 is still used when nothing else is shared");
  expect(molink::choose_video_codec(true, true, true, true, true, true) ==
             stream_choice::av1,
         "a hardware AV1 encoder keeps AV1 first");
}

void test_cpu_av1_gate() {
  using molink::av1_cpu_fast_enough;
  molink::av1_speed_sample sample;
  expect(!av1_cpu_fast_enough(sample, 30),
         "an untaken measurement never enables CPU AV1");
  sample.measured = true;
  sample.median_ms = 11.5;
  sample.width = 1920;
  sample.height = 1080;
  expect(av1_cpu_fast_enough(sample, 30),
         "11.5 ms per 1080p frame fits a 30 fps budget");
  expect(!av1_cpu_fast_enough(sample, 60),
         "the same encoder cannot also hold 60 fps");
  expect(av1_cpu_fast_enough(sample, 15), "15 fps is an easier budget");
  // The gate may spend 60% of the frame: 20 ms at 30 fps, 40 ms at 15 fps.
  sample.median_ms = 20.0;
  expect(av1_cpu_fast_enough(sample, 30), "exactly the share is still inside");
  sample.median_ms = 20.1;
  expect(!av1_cpu_fast_enough(sample, 30), "past the share is too slow");
  sample.median_ms = 40.0;
  expect(av1_cpu_fast_enough(sample, 15), "40 ms holds 15 fps");
  sample.median_ms = 40.1;
  expect(!av1_cpu_fast_enough(sample, 15), "40.1 ms does not hold 15 fps");
  sample.median_ms = 5.0;
  expect(!av1_cpu_fast_enough(sample, 0),
         "no target rate means no basis for a verdict");
  sample.median_ms = 0;
  expect(!av1_cpu_fast_enough(sample, 30),
         "a zero measurement is not evidence of speed");
}
}  // namespace

int main() {
  test_enters_after_enter_dwell();
  test_still_screen_never_enters();
  test_short_burst_does_not_enter();
  test_stream_mode_never_leaves_on_still();
  test_auto_mode_stays_streaming_after_entry();
  test_tiles_mode_never_enters();
  test_legacy_exit_hysteresis_still_available();
  test_hysteresis_keeps_the_stream();
  test_movement_resets_the_exit_clock();
  test_cooldown_blocks_an_immediate_switch_back();
  test_veto_drops_the_dwell();
  test_drag_veto_covers_the_whole_drag();
  test_slow_encoder_only_blocks_entering();
  test_force_and_rollback();
  test_force_respects_min_switch_interval();
  test_stream_force_allowed_respects_cooldown_and_latch();
  test_stream_always_no_force_rollback_storm();
  test_video_codec_choice();
  test_cpu_av1_gate();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
