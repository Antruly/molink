#include <cstdio>
#include <vector>

#include "capture/pacing_policy.h"

namespace {
int failures = 0;
int checks = 0;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

using molink::capture_pacing_policy;
using molink::pacing_pick;
using molink::pacing_pick_status;

std::vector<uint64_t> seqs_from(uint64_t first, uint64_t last) {
  std::vector<uint64_t> out;
  for (uint64_t s = first; s <= last; ++s) out.push_back(s);
  return out;
}

std::vector<uint64_t> times_every(uint64_t first, uint64_t step,
                                  std::size_t count) {
  std::vector<uint64_t> out;
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(first + i * step);
  }
  return out;
}

void test_initial_depth_and_empty_queue() {
  capture_pacing_policy policy;
  policy.reset(25);
  expect(policy.depth() >= 3 && policy.depth() <= 5,
         "initial depth starts in the 3..5 capacitor window");
  const std::vector<uint64_t> empty;
  const pacing_pick none = policy.pick(empty, empty, -1, 1000000);
  expect(none.status == pacing_pick_status::none,
         "empty queue picks nothing instead of emitting an empty frame");
  policy.note_sample(1000000);
  // One sample is not enough for a depth-3 waterline: wait, never re-encode.
  const pacing_pick walking =
      policy.pick(seqs_from(1, 1), times_every(1000000, 40000, 1), -1,
                  1010000);
  expect(walking.status == pacing_pick_status::wait,
         "a single sample waits for the waterline instead of repeating");
}

void test_steady_25fps_waterline() {
  capture_pacing_policy policy;
  policy.reset(25);
  // Model 25 fps sampling and 25 fps encoding: each pick consumes the frame
  // at the waterline and the next sample advances the window by one.
  const uint64_t step = 40000;
  uint64_t sample_seq = 0;
  uint64_t next_sample_us = 1000000;
  std::vector<uint64_t> seqs;
  std::vector<uint64_t> times;
  int64_t last_picked = -1;
  uint64_t now = 1000000;
  int picked = 0;
  uint64_t max_age = 0;
  int min_depth_seen = 99;
  int max_depth_seen = -1;

  auto push_until = [&](uint64_t until_us) {
    while (next_sample_us <= until_us) {
      seqs.push_back(++sample_seq);
      times.push_back(next_sample_us);
      policy.note_sample(next_sample_us);
      next_sample_us += step;
    }
  };

  now = 1000000 + 3 * step;
  push_until(now);
  for (int tick = 0; tick < 200; ++tick) {
    now += step;
    push_until(now);
    const pacing_pick pick =
        policy.pick(seqs, times, last_picked, now);
    if (pick.status == pacing_pick_status::ready) {
      expect(static_cast<int64_t>(pick.seq) > last_picked,
             "never encodes a sample twice");
      last_picked = static_cast<int64_t>(pick.seq);
      ++picked;
      if (pick.age_us > max_age) max_age = pick.age_us;
      min_depth_seen = std::min(min_depth_seen, pick.depth);
      max_depth_seen = std::max(max_depth_seen, pick.depth);
      // Drop picked and older, as the capture queue does.
      const auto it = std::find(seqs.begin(), seqs.end(), pick.seq);
      const std::size_t drop =
          static_cast<std::size_t>(it - seqs.begin()) + 1;
      seqs.erase(seqs.begin(), seqs.begin() + static_cast<long>(drop));
      times.erase(times.begin(), times.begin() + static_cast<long>(drop));
      policy.note_encode_done(5000, now + 1000);
    }
  }
  expect(picked >= 195, "steady 25/25 encodes about one frame per sample");
  expect(min_depth_seen >= 0 && max_depth_seen <= 5,
         "depth stays inside the 0..5 capacitor range");
  expect(max_age <= 300000, "steady picked age stays within 300 ms");
  expect(policy.snapshot(now).sampled_fps > 15.0,
         "sampled fps reflects the incoming stream");
}

void test_slow_encoder_drains_to_newest() {
  capture_pacing_policy policy;
  policy.reset(25);
  const uint64_t step = 40000;
  // Encoding takes 100 ms against a 40 ms sampling interval: the queue grows
  // and depth walks down to 0 so every encode picks the newest sample.
  uint64_t sample_seq = 0;
  uint64_t next_sample_us = 1000000;
  std::vector<uint64_t> seqs;
  std::vector<uint64_t> times;
  int64_t last_picked = -1;
  uint64_t now = 1000000;
  uint64_t max_age_late = 0;
  uint64_t first_forced_ready = 0;
  int picked = 0;
  bool encoded_older = false;

  auto push_until = [&](uint64_t until_us) {
    while (next_sample_us <= until_us) {
      seqs.push_back(++sample_seq);
      times.push_back(next_sample_us);
      policy.note_sample(next_sample_us);
      next_sample_us += step;
    }
  };
  now += 6 * step;
  push_until(now);
  for (int tick = 0; tick < 40; ++tick) {
    now += 100000;  // one encode every 100 ms
    push_until(now);
    const pacing_pick pick = policy.pick(seqs, times, last_picked, now);
    if (pick.status == pacing_pick_status::ready) {
      expect(static_cast<int64_t>(pick.seq) > last_picked,
             "slow encoder never re-encodes the same sample");
      last_picked = static_cast<int64_t>(pick.seq);
      ++picked;
      // Only the newest sampled frame may be encoded once depth reached 0.
      if (policy.depth() == 0 && pick.seq != seqs.back()) {
        encoded_older = true;
      }
      if (tick > 15) {
        if (pick.age_us > max_age_late) max_age_late = pick.age_us;
      }
      const auto it = std::find(seqs.begin(), seqs.end(), pick.seq);
      const std::size_t drop =
          static_cast<std::size_t>(it - seqs.begin()) + 1;
      seqs.erase(seqs.begin(), seqs.begin() + static_cast<long>(drop));
      times.erase(times.begin(), times.begin() + static_cast<long>(drop));
      policy.note_encode_done(100000, now);
      if (policy.depth() == 0 && first_forced_ready == 0) {
        first_forced_ready = now;
      }
    }
  }
  expect(policy.depth() == 0,
         "sustained slow encoding walks depth down to 0 (newest)");
  expect(picked >= 25, "slow encoder keeps producing frames");
  expect(max_age_late <= 200000,
         "depth 0 keeps the picked frame age within 200 ms");
  expect(!encoded_older, "at depth 0 every encode takes the newest sample");
  expect(first_forced_ready > 0, "depth reached 0 during the run");
}

void test_fast_encoder_does_not_repeat() {
  capture_pacing_policy policy;
  policy.reset(10);
  const uint64_t step = 100000;
  uint64_t sample_seq = 0;
  uint64_t next_sample_us = 1000000;
  std::vector<uint64_t> seqs;
  std::vector<uint64_t> times;
  int64_t last_picked = -1;
  uint64_t now = 1000000;
  int picked = 0;
  int waits = 0;
  int duplicates = 0;
  std::vector<uint64_t> picked_seqs;

  auto push_until = [&](uint64_t until_us) {
    while (next_sample_us <= until_us) {
      seqs.push_back(++sample_seq);
      times.push_back(next_sample_us);
      policy.note_sample(next_sample_us);
      next_sample_us += step;
    }
  };
  now = 1000000 + 3 * step;
  push_until(now);
  for (int tick = 0; tick < 50; ++tick) {
    now += 40000;  // encoder ticks at 25 fps, sampler at 10.
    push_until(now);
    const pacing_pick pick = policy.pick(seqs, times, last_picked, now);
    if (pick.status == pacing_pick_status::wait ||
        pick.status == pacing_pick_status::none) {
      ++waits;
      continue;
    }
    if (static_cast<int64_t>(pick.seq) <= last_picked) ++duplicates;
    last_picked = static_cast<int64_t>(pick.seq);
    picked_seqs.push_back(pick.seq);
    ++picked;
    expect(pick.seq == seqs.front(),
           "fast encoder picks the oldest unseen sample (no skip)");
    const auto it = std::find(seqs.begin(), seqs.end(), pick.seq);
    const std::size_t drop = static_cast<std::size_t>(it - seqs.begin()) + 1;
    seqs.erase(seqs.begin(), seqs.begin() + static_cast<long>(drop));
    times.erase(times.begin(), times.begin() + static_cast<long>(drop));
    policy.note_encode_done(5000, now);
  }
  expect(duplicates == 0, "fast encoder never encodes the same sample twice");
  expect(waits > 0, "fast encoder waits for samples instead of spinning");
  expect(picked <= 22 && picked >= 17,
         "fast encoder follows the 10 fps sampling rhythm");
  expect(policy.depth() >= 3 && policy.depth() <= 5,
         "fast encoder keeps depth in the 3..5 equilibrium");
  expect(policy.snapshot(now).encoded_fps <= 12.0 &&
             policy.snapshot(now).encoded_fps >= 8.0,
         "encoded fps follows the sampler, not the encoder tick rate");
}

void test_one_second_old_backlog_takes_latest() {
  capture_pacing_policy policy;
  policy.reset(25);
  // Five samples, the oldest 1.5 s old: picking must drop the old ones and
  // take the newest frame, never an expired one.
  const std::vector<uint64_t> seqs = seqs_from(1, 5);
  const std::vector<uint64_t> times = {1000000, 1040000, 1080000, 1120000,
                                       1160000};
  for (uint64_t ts : times) policy.note_sample(ts);
  const pacing_pick pick = policy.pick(seqs, times, -1, 2600000);
  expect(pick.status == pacing_pick_status::ready,
         "expired backlog still yields the newest frame");
  expect(pick.seq == 5, "the newest frame is chosen when the backlog is old");
  expect(pick.forced_latest, "the forced-latest rule is reported");
  expect(pick.depth == 0, "forced latest resets the waterline to newest");
  expect(pick.age_us == 2600000 - 1160000,
         "the forced frame is the newest sampled frame, not the backlog");
}

void test_stale_selected_frame_takes_latest() {
  capture_pacing_policy policy;
  policy.reset(25);
  // At depth 3 the selected frame is 1.2 s old even though a fresh sample
  // exists: rule 5 switches to the newest frame.
  std::vector<uint64_t> seqs;
  std::vector<uint64_t> times;
  for (uint64_t i = 1; i <= 5; ++i) {
    seqs.push_back(i);
    times.push_back(1000000 + (i - 1) * 300000);
    policy.note_sample(times.back());
  }
  const pacing_pick pick =
      policy.pick(seqs, times, -1, 1000000 + 4 * 300000 + 50000);
  expect(pick.status == pacing_pick_status::ready,
         "a stale selected frame still produces a frame");
  expect(pick.seq == 5, "a selected frame older than 1 s switches to newest");
  expect(pick.age_us == 50000, "picked age is the newest frame's age");
}

void test_depth_hysteresis() {
  capture_pacing_policy policy;
  policy.reset(25);
  const std::vector<uint64_t> seqs = {1, 2, 3, 4, 5, 6};
  std::vector<uint64_t> times;
  for (uint64_t i = 0; i < 6; ++i) {
    times.push_back(1000000 + i * 40000);
    policy.note_sample(times.back());
  }
  const int start_depth = policy.depth();
  policy.pick(seqs, times, -1, 1000000 + 5 * 40000);
  // Two slow encodes inside one dwell must move depth by at most one step.
  policy.note_encode_done(200000, 1500000);
  policy.note_encode_done(200000, 1520000);
  const int after_first = policy.depth();
  expect(after_first == start_depth - 1,
         "depth moves at most one step inside the dwell window");
  policy.note_encode_done(200000, 1750000);
  expect(policy.depth() == start_depth - 2,
         "after the dwell another slow encode moves depth again");
}

}  // namespace

int main() {
  test_initial_depth_and_empty_queue();
  test_steady_25fps_waterline();
  test_slow_encoder_drains_to_newest();
  test_fast_encoder_does_not_repeat();
  test_one_second_old_backlog_takes_latest();
  test_stale_selected_frame_takes_latest();
  test_depth_hysteresis();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
