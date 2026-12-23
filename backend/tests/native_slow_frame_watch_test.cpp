// Slow-frame watermark timing must match the Web viewer: five seconds after
// the last real picture frame the connected viewer shows the exact zh-CN
// watermark, and a new picture clears it immediately. Empty frames never
// restart the clock.
#include <cstdint>
#include <cstdio>
#include <cwchar>

#include "slow_frame_watch.h"

namespace {

int failures = 0;
int checks = 0;

using molink::native::watch::kSlowFrameWatermarkMs;
using molink::native::watch::kSlowFrameWatermarkText;
using molink::native::watch::should_show_slow_frame_watermark;
using molink::native::watch::slow_frame_watch;

void expect(bool value, const char* description) {
  ++checks;
  if (value) return;
  ++failures;
  std::fprintf(stderr, "FAIL: %s\n", description);
}

void test_constants() {
  expect(kSlowFrameWatermarkMs == 5000, "threshold is 5000 ms");
  expect(std::wcscmp(kSlowFrameWatermarkText,
                     L"对方采样性能过低，建议降低画质或帧率") == 0,
         "exact zh-CN watermark text");
}

void test_threshold_boundary() {
  expect(!should_show_slow_frame_watermark(false, 6000),
         "disconnected never shows the watermark");
  expect(!should_show_slow_frame_watermark(true, 0),
         "a fresh picture shows no watermark");
  expect(!should_show_slow_frame_watermark(true, 4999),
         "4999 ms shows no watermark");
  expect(should_show_slow_frame_watermark(true, 5000),
         "5000 ms shows the watermark");
  expect(should_show_slow_frame_watermark(true, 5001),
         "past 5000 ms keeps the watermark");
  expect(!should_show_slow_frame_watermark(false, 100000),
         "not connected hides an overdue watermark");
  expect(should_show_slow_frame_watermark(true, 1500, 1500),
         "custom threshold boundary is inclusive");
}

void test_watch_lifecycle() {
  slow_frame_watch watch;
  expect(!watch.should_show(true, 10000), "an unstarted watch shows nothing");
  expect(watch.elapsed_ms(10000) == 0, "unstarted elapsed is zero");

  watch.note_connected(1000);
  expect(watch.started(), "welcome starts the clock");
  expect(watch.elapsed_ms(1000) == 0, "clock starts at welcome");
  expect(!watch.should_show(true, 5999), "no watermark just before 5 s");
  expect(watch.should_show(true, 6000), "watermark appears at 5 s");
  expect(!watch.should_show(false, 6000),
         "disconnected state hides the watermark");

  // Repeated welcome/tick calls must not restart the clock, and empty
  // heartbeat frames simply never call note_picture.
  watch.note_connected(5500);
  expect(watch.should_show(true, 6000),
         "repeated connected notification keeps the clock");

  watch.note_picture(7000);
  expect(!watch.should_show(true, 7000),
         "a new picture clears the watermark immediately");
  expect(!watch.should_show(true, 11999),
         "the watermark clock restarts from the new picture");
  expect(watch.should_show(true, 12000),
         "the watermark returns after another 5 s without a picture");

  watch.reset();
  expect(!watch.started(), "reset drops the anchor");
  expect(!watch.should_show(true, 100000),
         "a reset watch shows no watermark");
}

void test_picture_before_welcome() {
  slow_frame_watch watch;
  watch.note_picture(500);
  watch.note_connected(1000);
  expect(watch.last_picture_ms() == 500,
         "connected does not overwrite an existing picture timestamp");
  expect(watch.elapsed_ms(1000) == 500,
         "elapsed counts from the picture, not from welcome");
}

}  // namespace

int main() {
  test_constants();
  test_threshold_boundary();
  test_watch_lifecycle();
  test_picture_before_welcome();
  std::printf("%d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
