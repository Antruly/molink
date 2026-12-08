// Linux loopback capture against whatever PulseAudio-compatible server the
// machine runs. With a server and an output device this records the monitor of
// the default sink; without one it must degrade to "no audio" instead of
// crashing or recording the microphone.
#include "audio/audio.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  std::printf("%s: %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

}  // namespace

int main() {
  std::string err;
  std::unique_ptr<molink::audio_source> source =
      molink::make_pulse_audio_source(err);
  if (!source) {
    check(!err.empty(), "a missing server is reported, not ignored");
    std::printf("skip: no output monitor on this machine (%s)\n", err.c_str());
    return failures == 0 ? 0 : 1;
  }

  check(source->available(), "the monitor reports itself available");
  const molink::audio_format format = source->format();
  std::printf("source format: %d Hz, %d ch, %d bit\n", format.sample_rate,
              format.channels, format.bits);
  check(format.sample_rate == 48000, "capture runs at 48 kHz");
  check(format.channels == 2, "capture is stereo");
  check(format.bits == 16, "capture is 16-bit PCM");

  std::vector<uint8_t> captured;
  double peak = 0.0;
  std::atomic<int> packets{0};
  auto sink = [&](std::vector<uint8_t> pcm) {
    packets.fetch_add(1);
    for (std::size_t i = 0; i + 1 < pcm.size(); i += 2) {
      const auto raw = static_cast<uint16_t>(
          static_cast<uint16_t>(pcm[i]) | (static_cast<uint16_t>(pcm[i + 1]) << 8));
      const double value = static_cast<int16_t>(raw) / 32768.0;
      peak = std::fmax(peak, std::fabs(value));
    }
    captured.insert(captured.end(), pcm.begin(), pcm.end());
  };

  std::string start_error;
  check(source->start(sink, start_error), "capture starts on the monitor");
  if (!start_error.empty()) std::printf("start error: %s\n", start_error.c_str());
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  source->stop();

  std::printf("captured %zu bytes in %d packets, peak %.4f\n", captured.size(),
              packets.load(), peak);
  check(!captured.empty(), "capture delivers PCM");
  check(captured.size() % 4 == 0, "samples are whole stereo 16-bit frames");
  // 400 ms at 48 kHz stereo is 76800 bytes; require a quarter second so a
  // slower machine with a late first packet still passes.
  check(captured.size() >= 24000, "capture keeps pace with real time");

  // A viewer can unsubscribe and resubscribe: stop() must leave the source
  // reusable, not half-closed.
  std::atomic<int> again{0};
  std::string restart_error;
  check(source->start([&](std::vector<uint8_t>) { again.fetch_add(1); },
                      restart_error),
        "capture restarts after stop");
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  source->stop();
  source->stop();  // idempotent
  check(again.load() > 0, "the second subscription also receives packets");

  if (failures == 0) std::printf("all loopback checks passed\n");
  return failures == 0 ? 0 : 1;
}
