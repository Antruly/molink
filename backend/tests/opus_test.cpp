// Opus encoder: framing, bitrate and round-trip fidelity against the library
// itself. The hub half checks that one capture can serve a PCM listener and an
// Opus listener at the same time and that the silence gate drops partial
// frames instead of stitching them together.
//
// libopus is opened with dlopen, exactly like the encoder does, so the test runs
// on hosts where only the runtime package is installed.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "audio/audio.h"
#include "audio/opus_encoder.h"

#if defined(_WIN32)

// The Windows build has no libopus until the library ships with the installer;
// opus_encoder_win32.cpp reports "unavailable" there. CTest reads 77 as skip.
int main() {
  std::printf("SKIP: the opus encoder is not bundled on this platform\n");
  return 77;
}

#else

#include <dlfcn.h>

#include <algorithm>

namespace {

int failures = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    if (!(cond)) {                                                     \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__,     \
                   #cond);                                             \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

using molink::audio_format;
using molink::audio_hub;
using molink::audio_hub_options;
using molink::audio_opus_packet;
using molink::audio_pcm;
using molink::audio_pcm_ptr;
using molink::audio_source;

class fake_source final : public audio_source {
 public:
  explicit fake_source(audio_format format) : format_(format) {}

  bool available() const override { return true; }
  audio_format format() const override { return format_; }
  std::string backend() const override { return "fake"; }
  bool start(sink callback, std::string&) override {
    sink_ = std::move(callback);
    return true;
  }
  void stop() override { sink_ = nullptr; }

  void emit_samples(const std::vector<int16_t>& samples) {
    std::vector<uint8_t> bytes(samples.size() * 2);
    for (std::size_t i = 0; i < samples.size(); ++i) {
      const uint16_t value = static_cast<uint16_t>(samples[i]);
      bytes[i * 2] = static_cast<uint8_t>(value & 0xffu);
      bytes[i * 2 + 1] = static_cast<uint8_t>((value >> 8) & 0xffu);
    }
    if (sink_) sink_(std::move(bytes));
  }

 private:
  audio_format format_;
  sink sink_;
};

/// 1 kHz tone in interleaved frames, the shape a desktop loopback produces.
std::vector<int16_t> tone(int frames, int channels, int rate, double gain) {
  std::vector<int16_t> samples(static_cast<std::size_t>(frames) * channels);
  for (int frame = 0; frame < frames; ++frame) {
    const double phase =
        2.0 * 3.141592653589793 * 1000.0 * frame / rate;
    const auto value = static_cast<int16_t>(std::sin(phase) * gain);
    for (int channel = 0; channel < channels; ++channel) {
      samples[static_cast<std::size_t>(frame) * channels + channel] = value;
    }
  }
  return samples;
}

double rms(const std::vector<int16_t>& samples) {
  if (samples.empty()) return 0.0;
  double sum = 0.0;
  for (int16_t sample : samples) {
    const double value = static_cast<double>(sample);
    sum += value * value;
  }
  return std::sqrt(sum / static_cast<double>(samples.size()));
}

/// Minimal decoder binding: the encoder only needs the other direction, so the
/// test opens the decode entry points itself.
struct decoder_api {
  void* library = nullptr;
  void* (*create)(int32_t rate, int channels, int* error) = nullptr;
  int (*decode)(void* state, const unsigned char* data, int32_t len,
                int16_t* pcm, int frame_size, int decode_fec) = nullptr;
  void (*destroy)(void* state) = nullptr;
};

const decoder_api& decoder() {
  static const decoder_api api = [] {
    decoder_api out;
    out.library = dlopen("libopus.so.0", RTLD_NOW | RTLD_LOCAL);
    if (out.library == nullptr) out.library = dlopen("libopus.so", RTLD_NOW);
    if (out.library == nullptr) return out;
    out.create = reinterpret_cast<decltype(out.create)>(
        dlsym(out.library, "opus_decoder_create"));
    out.decode = reinterpret_cast<decltype(out.decode)>(
        dlsym(out.library, "opus_decode"));
    out.destroy = reinterpret_cast<decltype(out.destroy)>(
        dlsym(out.library, "opus_decoder_destroy"));
    return out;
  }();
  return api;
}

void test_format_support() {
  CHECK(molink::opus_available());
  CHECK(molink::opus_supports(audio_format{48000, 2, 16}));
  CHECK(molink::opus_supports(audio_format{24000, 1, 16}));
  CHECK(molink::opus_supports(audio_format{16000, 1, 16}));
  // 44.1 kHz and three channels are outside the codec, so the hub must keep the
  // PCM path for those formats rather than fail at the first packet.
  CHECK(!molink::opus_supports(audio_format{44100, 2, 16}));
  CHECK(!molink::opus_supports(audio_format{48000, 3, 16}));
  CHECK(molink::opus_bitrate_for(2) == 64000);
  CHECK(molink::opus_bitrate_for(1) == 32000);
}

void test_encode_framing_and_bitrate() {
  const audio_format format{48000, 2, 16};
  std::string error;
  auto encoder = molink::make_opus_encoder(format, 64000, error);
  CHECK(encoder != nullptr);
  if (!encoder) {
    std::fprintf(stderr, "encoder: %s\n", error.c_str());
    return;
  }
  CHECK(encoder->frame_samples() == 960);
  CHECK(encoder->bitrate() >= 32000 && encoder->bitrate() <= 128000);
  CHECK(encoder->backend().find("libopus") == 0);

  // 6 s of tone handed over in 7 ms pieces: the encoder has to accumulate
  // partial frames and only emit full 20 ms ones.
  const int chunk_frames = 336;  // 7 ms at 48 kHz
  const int total_frames = 48000 * 6;
  std::vector<std::vector<uint8_t>> packets;
  const std::vector<int16_t> source = tone(total_frames, format.channels,
                                           format.sample_rate, 9000.0);
  for (int offset = 0; offset < total_frames; offset += chunk_frames) {
    const int frames = std::min(chunk_frames, total_frames - offset);
    encoder->encode(source.data() +
                        static_cast<std::size_t>(offset) * format.channels,
                    static_cast<std::size_t>(frames) * format.channels,
                    packets);
  }
  // 6 s / 20 ms = 300 packets; the leftover after the last full frame is held
  // back rather than padded.
  CHECK(packets.size() == 300);
  double bytes = 0.0;
  for (const auto& packet : packets) {
    CHECK(packet.size() >= 4 && packet.size() <= 400);
    bytes += static_cast<double>(packet.size());
  }
  const double kbps = bytes * 8.0 / 1000.0 / 6.0;
  std::printf("opus: %zu packets, %.0f bytes, %.1f kbps (target %d)\n",
              packets.size(), bytes, kbps, encoder->bitrate());
  // The point of the slice: a sixth of what 48 kHz stereo PCM costs.
  CHECK(kbps < 100.0);

  const decoder_api& decode = decoder();
  CHECK(decode.create != nullptr);
  if (decode.create == nullptr) return;
  int decode_error = 0;
  void* state = decode.create(format.sample_rate, format.channels,
                              &decode_error);
  CHECK(state != nullptr);
  if (state == nullptr) return;
  std::vector<int16_t> decoded;
  decoded.reserve(static_cast<std::size_t>(total_frames) * format.channels);
  for (const auto& packet : packets) {
    std::vector<int16_t> frame(
        static_cast<std::size_t>(encoder->frame_samples()) * format.channels);
    const int frames = decode.decode(
        state, packet.data(), static_cast<int32_t>(packet.size()), frame.data(),
        encoder->frame_samples(), 0);
    CHECK(frames == encoder->frame_samples());
    if (frames <= 0) break;
    decoded.insert(decoded.end(), frame.begin(),
                   frame.begin() +
                       static_cast<std::ptrdiff_t>(frames) * format.channels);
  }
  decode.destroy(state);
  CHECK(decoded.size() >= source.size() - 960 * 2);
  const double before = rms(source);
  const double after = rms(decoded);
  std::printf("opus: rms in %.1f out %.1f (%.2f x)\n", before, after,
              after / before);
  CHECK(before > 1000.0);
  CHECK(after > before * 0.8 && after < before * 1.2);
}

void test_hub_serves_both_codecs() {
  audio_hub_options options;
  options.quality = "high";
  options.silence_packets = 3;
  uint64_t clock = 1000;
  options.now_ms = [&clock] { return clock; };
  auto source = std::make_unique<fake_source>(audio_format{48000, 2, 16});
  fake_source* capture = source.get();
  audio_hub hub(std::move(source), options);
  CHECK(hub.opus_available());

  int pcm_packets = 0;
  int pcm_resumes = 0;
  int opus_packets = 0;
  int opus_resumes = 0;
  std::size_t opus_bytes = 0;
  std::vector<int16_t> decoded;
  const decoder_api& decode = decoder();
  int decode_error = 0;
  void* state =
      decode.create != nullptr ? decode.create(48000, 2, &decode_error)
                               : nullptr;

  std::string error;
  CHECK(hub.subscribe(
            [&](audio_pcm_ptr pcm, bool resume) {
              ++pcm_packets;
              if (resume) ++pcm_resumes;
              CHECK(pcm->size() == 1920);  // 960 frames, stereo
            },
            error) != 0);
  CHECK(hub.subscribe_opus(
            [&](audio_opus_packet packet, bool resume) {
              ++opus_packets;
              if (resume) ++opus_resumes;
              opus_bytes += packet->size();
              if (state != nullptr) {
                std::vector<int16_t> frame(1920);
                const int frames = decode.decode(
                    state, packet->data(),
                    static_cast<int32_t>(packet->size()), frame.data(), 960, 0);
                if (frames > 0) {
                  decoded.insert(
                      decoded.end(), frame.begin(),
                      frame.begin() + static_cast<std::ptrdiff_t>(frames) * 2);
                }
              }
            },
            error) != 0);

  const int frame = 960;
  const std::vector<int16_t> chunk = tone(frame, 2, 48000, 9000.0);
  for (int i = 0; i < 50; ++i) {
    clock += 20;
    capture->emit_samples(chunk);
  }
  CHECK(pcm_packets == 50);
  CHECK(opus_packets == 50);
  CHECK(opus_bytes > 0);
  // PCM: 50 * 1920 samples * 2 bytes = 192 000 bytes in one second. Opus at
  // 64 kbps is about 8 000, so the gate is a coarse sanity check on the wire
  // saving, not on the codec's exact rate.
  CHECK(opus_bytes < 20000);
  std::printf("hub: %d pcm / %d opus packets, %zu opus bytes in 1 s\n",
              pcm_packets, opus_packets, opus_bytes);
  if (!decoded.empty()) {
    const double before = rms(chunk);
    const double after = rms(decoded);
    CHECK(after > before * 0.7 && after < before * 1.3);
  }

  const molink::audio_hub_stats stats = hub.take_stats();
  CHECK(stats.listeners == 2);
  // The same capture, two encodings: the rate the stats panel shows is the sum
  // of what each listener actually received, not PCM for both. One second of
  // 48 kHz stereo PCM alone is 1 536 kbps, so the 64 kbps Opus leg adds very
  // little on top; the assertion keeps a doubled PCM fan-out from slipping in.
  CHECK(stats.kbps > 1400.0 && stats.kbps < 1700.0);

  hub.unsubscribe(1);
  hub.unsubscribe(2);
  if (state != nullptr) decode.destroy(state);
}

void test_silence_gate_drops_partial_frame() {
  audio_hub_options options;
  options.quality = "high";
  options.silence_packets = 2;
  uint64_t clock = 1000;
  options.now_ms = [&clock] { return clock; };
  auto source = std::make_unique<fake_source>(audio_format{48000, 2, 16});
  fake_source* capture = source.get();
  audio_hub hub(std::move(source), options);

  std::vector<bool> resumes;
  std::vector<std::size_t> sizes;
  std::string error;
  CHECK(hub.subscribe_opus(
            [&](audio_opus_packet packet, bool resume) {
              resumes.push_back(resume);
              sizes.push_back(packet->size());
            },
            error) != 0);

  const std::vector<int16_t> ten_ms(960, 4000);  // half a frame, stereo
  const std::vector<int16_t> silent(1920, 0);
  // A half frame, then silence long enough to close the gate. The gate lets the
  // first silent packet through (it needs `silence_packets` of them to mute),
  // and that packet completes the frame the tone started.
  clock += 20;
  capture->emit_samples(ten_ms);
  CHECK(sizes.empty());
  clock += 20;
  capture->emit_samples(silent);
  CHECK(sizes.size() == 1);
  for (int i = 0; i < 3; ++i) {
    clock += 20;
    capture->emit_samples(silent);
  }
  CHECK(sizes.size() == 1);
  // One more half frame after the gate: still no packet, the old half is gone.
  clock += 20;
  capture->emit_samples(ten_ms);
  CHECK(sizes.size() == 1);
  // A full frame after the resume finishes the packet and carries the flag.
  clock += 20;
  capture->emit_samples(ten_ms);
  CHECK(sizes.size() == 2);
  if (sizes.size() == 2) CHECK(resumes[1]);
}

}  // namespace

int main() {
  if (!molink::opus_available()) {
    // No libopus on this machine: the host keeps sending PCM, so there is
    // nothing to check here. CI reports this as a skip, not a failure.
    std::printf("SKIP: libopus is not installed\n");
    return 77;
  }
  test_format_support();
  test_encode_framing_and_bitrate();
  test_hub_serves_both_codecs();
  test_silence_gate_drops_partial_frame();
  if (failures != 0) {
    std::fprintf(stderr, "%d check(s) failed\n", failures);
    return 1;
  }
  std::printf("opus encoder: all checks passed\n");
  return 0;
}

#endif  // !defined(_WIN32)
