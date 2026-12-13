// The host-side media window: injected clock, fake frames and packets, and
// the exact counters the `video.pipeline` summary reports.
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>

#include "capture/pipeline_stats.h"

namespace {

int g_failures = 0;
int g_checks = 0;
uint64_t g_now = 0;

void expect(bool ok, const char* what) {
  ++g_checks;
  if (!ok) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

void test_trigger_names() {
  expect(std::string(molink::capture_trigger_name(
             molink::capture_trigger::timer)) == "timer",
         "the timer trigger has a stable name");
  expect(std::string(molink::capture_trigger_name(
             molink::capture_trigger::change)) == "change",
         "the change trigger has a stable name");
  expect(std::string(molink::capture_trigger_name(
             molink::capture_trigger::input)) == "input",
         "the input trigger has a stable name");
}

void test_percentile() {
  std::vector<uint64_t> samples;
  for (uint64_t i = 1; i <= 100; ++i) samples.push_back(i);
  expect(molink::percentile95(samples) == 95,
         "p95 of 1..100 is the 95th value");
  expect(molink::percentile95({}) == 0, "an empty sample set is zero");
  expect(molink::percentile95({7}) == 7, "one sample is its own p95");
  // Input order must not matter.
  expect(molink::percentile95({100, 1, 50, 2, 99}) == 100,
         "nearest-rank p95 of five samples is the maximum");
}

void test_window_and_counters() {
  g_now = 1000;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);

  // 100 captures: trigger delay and encode time both 1..100 us.
  for (uint64_t i = 1; i <= 100; ++i) {
    monitor.note_capture(molink::capture_trigger::change, 1000, 1000 + i,
                         2000, 3000, 3000 + i, 0);
  }
  // One frame from a source that did not measure (all stamps zero): it still
  // counts as captured, but not as encoded and adds no samples.
  monitor.note_capture(molink::capture_trigger::timer, 0, 0, 0, 0, 0, 0);
  expect(!monitor.due(), "the window is not due before two seconds");

  // 100 packets, ages 1..100 ms. The monitor clocks the send at the injected
  // "now", so move the clock past the capture stamps first.
  g_now = 500000;
  for (uint64_t i = 1; i <= 100; ++i) {
    monitor.note_sent(500000 - i * 1000, 10);
  }
  monitor.note_sent_bytes(64);
  monitor.note_dropped(5);
  monitor.note_dropped(2);
  monitor.note_send_state(10, 40);
  monitor.note_send_state(35, 40);
  monitor.note_send_state(0, 10);

  g_now = 2001000;
  expect(monitor.due(), "the two-second boundary makes the window due");
  const molink::pipeline_snapshot snapshot = monitor.take();
  expect(snapshot.captured == 101, "every frame counts as captured");
  expect(snapshot.encoded == 100, "an untimed frame is not encoded");
  expect(snapshot.sent == 100, "every handed-over packet counts as sent");
  expect(snapshot.dropped == 7, "skipped frames accumulate");
  expect(snapshot.queue_depth == 30, "queue depth is the worst backlog seen");
  expect(snapshot.age_p95_us == 95000, "send age p95 is 95 ms");
  expect(snapshot.encode_p95_us == 95, "encode p95 is 95 us");
  expect(snapshot.trigger_delay_p95_us == 95, "trigger delay p95 is 95 us");
  expect(snapshot.input_delay_p95_us == 0, "no input sample stays zero");
  expect(snapshot.triggers[static_cast<std::size_t>(
             molink::capture_trigger::change)] == 100,
         "the trigger histogram counts the change frames");
  expect(snapshot.triggers[static_cast<std::size_t>(
             molink::capture_trigger::timer)] == 1,
         "the trigger histogram counts the timer frame");
  expect(snapshot.window_us == 2000000, "the window reports its length");
  expect(snapshot.kbps > 4.2 && snapshot.kbps < 4.3,
         "kbps is bytes over the window in kilobits");

  // take() starts a fresh window at the same instant.
  expect(!monitor.due(), "take rests the window");
  g_now += 10;
  const molink::pipeline_snapshot empty = monitor.take();
  expect(empty.captured == 0 && empty.sent == 0 && empty.dropped == 0,
         "take resets the counters");
  expect(empty.queue_depth == 0, "take resets the queue depth");
}

void test_input_delay() {
  g_now = 500;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  monitor.note_capture(molink::capture_trigger::change, 500, 1000, 2000, 2000,
                       3000, 30000);
  monitor.note_capture(molink::capture_trigger::change, 500, 1000, 2000, 2000,
                       3000, 100000);
  monitor.note_capture(molink::capture_trigger::change, 500, 1000, 2000, 2000,
                       3000, 0);
  g_now += 2000000;
  const molink::pipeline_snapshot snapshot = monitor.take();
  expect(snapshot.input_delay_p95_us == 100000,
         "input-to-grab delay uses only recent-input samples");
}

void test_peek_does_not_reset() {
  g_now = 100;
  molink::pipeline_monitor monitor([] { return g_now; }, 1000);
  monitor.note_capture(molink::capture_trigger::timer, 100, 200, 300, 300,
                       400, 0);
  const molink::pipeline_snapshot first = monitor.peek();
  const molink::pipeline_snapshot second = monitor.peek();
  expect(first.captured == 1 && second.captured == 1,
         "peek leaves the window intact");
  g_now += 1000;
  expect(monitor.take().captured == 1, "take returns the peeked window");
  expect(monitor.peek().captured == 0, "the next window is empty");
}

void test_sample_cap_keeps_the_distribution() {
  g_now = 0;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  // More samples than the cap: every value 1..N appears, so the p95 must be
  // near the top of the range rather than pinned to an early truncation.
  const uint64_t count = molink::pipeline_monitor::kMaxSamples * 2 + 500;
  for (uint64_t i = 1; i <= count; ++i) {
    monitor.note_capture(molink::capture_trigger::change, 1000, 1000, 2000,
                         2000, 2000 + i, 0);
  }
  g_now += 2000000;
  const molink::pipeline_snapshot snapshot = monitor.take();
  expect(snapshot.encoded == count, "every frame is still counted");
  expect(snapshot.encode_p95_us > count / 2,
         "the capped sample set still reflects the upper tail");
}

void test_grab_samples() {
  g_now = 0;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  // Four grabs, one of which the backend could not time. The untimed one is
  // not a zero-cost sample: it is simply absent.
  monitor.note_grab(1000);
  monitor.note_grab(3000);
  monitor.note_grab(0);
  monitor.note_grab(2000);
  const molink::pipeline_snapshot peeked = monitor.peek();
  expect(peeked.grabs == 3, "an untimed grab adds no sample and no count");
  expect(peeked.grab_max_us == 3000, "grab max is the slowest screen read");
  expect(peeked.grab_p95_us == 3000, "grab p95 of three samples is the max");
  g_now += 2000000;
  expect(monitor.due(), "grab samples alone make the window due");
  const molink::pipeline_snapshot snapshot = monitor.take();
  expect(snapshot.grabs == 3, "the window reports how many grabs it saw");
  const molink::pipeline_snapshot next = monitor.take();
  expect(next.grabs == 0 && next.grab_p95_us == 0 && next.grab_max_us == 0,
         "take resets the grab window");
}

void test_grab_skips() {
  g_now = 0;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  // A still desktop on X11: the damage watch rules the slot out before the
  // read, which is neither a grab nor a frame.
  monitor.note_grab_skip();
  monitor.note_grab_skip();
  monitor.note_grab(1500);
  monitor.note_grab_skip();
  const molink::pipeline_snapshot peeked = monitor.peek();
  expect(peeked.grab_skips == 3, "every skipped slot is counted");
  expect(peeked.grabs == 1, "skips never count as reads");
  expect(peeked.captured == 0, "a skipped slot publishes no frame");
  g_now += 2000000;
  expect(monitor.due(), "skips alone make the window due");
  const molink::pipeline_snapshot snapshot = monitor.take();
  expect(snapshot.grab_skips == 3 && snapshot.grabs == 1,
         "the window reports reads and skips separately");
  expect(monitor.take().grab_skips == 0, "take resets the skip count");
}

void test_capture_liveness() {
  g_now = 1000000;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  // Nothing has been published or read yet: 0 means "never", not "just now".
  const molink::pipeline_snapshot fresh = monitor.peek();
  expect(fresh.since_frame_us == 0 && fresh.since_read_us == 0,
         "no frame and no read report zero age");

  // One frame, then three seconds of nothing. Publishing a frame implies a
  // read, so both ages point at the same instant.
  monitor.note_capture(molink::capture_trigger::change, 0, 0, 0, 0, 0, 0);
  g_now += 3000000;  // past the window boundary
  const molink::pipeline_snapshot idle = monitor.peek();
  expect(idle.since_frame_us == 3000000,
         "the frame age counts from the last published frame");
  expect(idle.since_read_us == 3000000,
         "a published frame also stamps the read");

  // A still desktop on X11: the damage watch keeps ruling slots out without
  // publishing anything, so the frame age grows while the read age stays
  // short. That pair is what separates "nothing changed" from "loop stopped".
  monitor.note_grab_skip();
  g_now += 2000000;
  const molink::pipeline_snapshot still = monitor.take();
  expect(still.since_frame_us == 5000000,
         "the frame age survives a window boundary");
  expect(still.since_read_us == 2000000,
         "a skipped slot refreshes the read age");

  // A read that publishes nothing -- a full grab that found no changed tile --
  // still refreshes the read age, even when the backend does not time it.
  monitor.note_grab(0);
  g_now += 500000;
  const molink::pipeline_snapshot read_only = monitor.peek();
  expect(read_only.since_read_us == 500000,
         "an untimed read refreshes the read age");
  expect(read_only.since_frame_us == 5500000,
         "a read alone does not move the frame age");

  // A new frame resets both, so the pair never disagrees for long.
  monitor.note_capture(molink::capture_trigger::input, 0, 0, 0, 0, 0, 0);
  const molink::pipeline_snapshot moved = monitor.peek();
  expect(moved.since_frame_us == 0 && moved.since_read_us == 0,
         "a published frame resets both ages");
}

void test_liveness_verdict() {
  using molink::capture_liveness;
  const auto verdict = [](bool sampled, uint64_t read_us, uint64_t frame_us,
                          bool watching) {
    return std::string(molink::capture_liveness_name(
        molink::classify_capture_liveness(sampled, read_us, frame_us,
                                          watching)));
  };
  const uint64_t stall = molink::kCaptureStallReadUs;
  const uint64_t idle = molink::kCaptureIdleFrameUs;

  expect(verdict(false, 0, 0, true) == "unknown",
         "a watching host that never read says unknown, not live");
  expect(verdict(false, 0, 0, false) == "paused",
         "no viewer outranks a missing read");
  expect(verdict(true, 0, 0, false) == "paused",
         "a sleeping capture thread is paused, however fresh its ages are");
  expect(verdict(true, 0, 0, true) == "live",
         "a frame published this instant is live");
  expect(verdict(true, stall - 1, 0, true) == "live",
         "just under the stall threshold is still live");
  expect(verdict(true, stall, 0, true) == "stalled",
         "the stall threshold is inclusive");
  expect(verdict(true, 400000, idle, true) == "idle",
         "fresh reads with an old frame are a still desktop");
  expect(verdict(true, stall, idle, true) == "stalled",
         "a stale read outranks idle: it is the reason the frame is old");
  // The names are part of the JSON and the log line, so a rename has to be a
  // deliberate protocol change rather than a drive-by edit.
  expect(std::string(molink::capture_liveness_name(
             capture_liveness::live)) == "live" &&
             std::string(molink::capture_liveness_name(
                 capture_liveness::paused)) == "paused",
         "liveness names are stable");
}

void test_resume_restarts_the_read_clock() {
  using molink::capture_liveness;
  // A real host stamps epoch microseconds; starting at 0 would collide with
  // the "never sampled" sentinel.
  g_now = 1000000;
  molink::pipeline_monitor monitor([] { return g_now; }, 2000000);
  expect(!monitor.peek().sampled, "a host that never read reports no sample");
  monitor.note_capture(molink::capture_trigger::initial, 0, 0, 0, 0, 0, 0);
  expect(monitor.peek().sampled, "a published frame counts as a read");

  // A minute with nobody watching: the thread sleeps, so both ages grow. That
  // is a pause, and the classifier must not turn it into a stall.
  g_now += 60000000;
  const molink::pipeline_snapshot paused = monitor.peek();
  expect(paused.since_read_us == 60000000,
         "the read age grows while the thread sleeps");
  expect(molink::classify_capture_liveness(
             paused.sampled, paused.since_read_us, paused.since_frame_us,
             false) == capture_liveness::paused,
         "a host with no viewer is paused, not stalled");

  // The viewer attaches: the read clock starts over, the frame age does not,
  // and nothing is counted as a read.
  monitor.note_sampling_resumed();
  const molink::pipeline_snapshot resumed = monitor.peek();
  expect(resumed.since_read_us == 0,
         "resuming restarts the read age");
  expect(resumed.since_frame_us == 60000000,
         "resuming leaves the frame age alone");
  expect(resumed.captured == 1 && resumed.grabs == 0 &&
             resumed.grab_skips == 0,
         "resuming is not a read and counts no frame");
  expect(molink::classify_capture_liveness(
             resumed.sampled, resumed.since_read_us, resumed.since_frame_us,
             true) == capture_liveness::idle,
         "the first poll after a resume is idle, never stalled");
}

// The `capture-stats` text every viewer receives: the rate fields a viewer
// already used, plus the verdict so a frozen picture can name its cause. The
// names must be the same closed set `/api/stats` prints.
void test_capture_stats_message() {
  const std::string idle =
      molink::capture_stats_message(0.0, 30, 4.25, true,
                                    molink::capture_liveness::idle);
  expect(idle.find("\"type\":\"capture-stats\"") != std::string::npos,
         "the message keeps its type so older viewers ignore it");
  expect(idle.find("\"fps\":0.0") != std::string::npos,
         "a still desktop reports 0.0 fps without inventing frames");
  expect(idle.find("\"target_fps\":30") != std::string::npos,
         "the requested rate rides along");
  expect(idle.find("\"build_ms\":4.2") != std::string::npos ||
             idle.find("\"build_ms\":4.3") != std::string::npos,
         "the encode time keeps one decimal");
  expect(idle.find("\"active\":true") != std::string::npos,
         "an awake capture thread says so");
  expect(idle.find("\"state\":\"idle\"") != std::string::npos,
         "the verdict names the idle desktop");

  const std::string stalled = molink::capture_stats_message(
      12.5, 60, 8.0, true, molink::capture_liveness::stalled);
  expect(stalled.find("\"state\":\"stalled\"") != std::string::npos,
         "a stalled loop reaches the viewer by name");

  // Every verdict the classifier can return has a name the message can carry,
  // so a viewer never has to guess at an empty string.
  for (int i = 0; i < static_cast<int>(molink::capture_liveness::count); ++i) {
    const auto state = static_cast<molink::capture_liveness>(i);
    const std::string name = molink::capture_liveness_name(state);
    expect(!name.empty(), "every liveness state has a stable name");
    const std::string text = molink::capture_stats_message(1.0, 15, 1.0, false,
                                                           state);
    expect(text.find("\"state\":\"" + name + "\"") != std::string::npos,
           "the message prints the classifier's own name");
    expect(text.find("\"active\":false") != std::string::npos,
           "a sleeping thread is reported as inactive");
  }
}

}  // namespace

int main() {
  test_trigger_names();
  test_percentile();
  test_window_and_counters();
  test_input_delay();
  test_grab_samples();
  test_grab_skips();
  test_capture_liveness();
  test_liveness_verdict();
  test_resume_restarts_the_read_clock();
  test_capture_stats_message();
  test_peek_does_not_reset();
  test_sample_cap_keeps_the_distribution();
  std::printf("%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
