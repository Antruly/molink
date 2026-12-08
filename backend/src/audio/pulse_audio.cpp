#include "audio/audio.h"

#if defined(__linux__)

#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace molink {
namespace {

// The PulseAudio client is loaded at runtime rather than linked at build time.
// Every Linux desktop already ships libpulse-simple, but the development
// headers are not installed on the machines that build the core, and a host
// running on a headless server must still start with no sound daemon at all.
// Loading on first use keeps the binary self-contained and turns a missing
// server into "no audio" instead of a loader error.
//
// The two structs below are the only ABI surface we touch; both are frozen in
// pulse/sample.h and pulse/def.h.
struct pa_sample_spec_abi {
  int32_t format;  // pa_sample_format_t
  uint32_t rate;
  uint8_t channels;
};
static_assert(sizeof(pa_sample_spec_abi) == 12,
              "pa_sample_spec layout drifted from the libpulse ABI");

struct pa_buffer_attr_abi {
  uint32_t maxlength;
  uint32_t tlength;
  uint32_t prebuf;
  uint32_t minreq;
  uint32_t fragsize;
};
static_assert(sizeof(pa_buffer_attr_abi) == 20,
              "pa_buffer_attr layout drifted from the libpulse ABI");

// Values from pulse/sample.h and pulse/def.h; the enums are stable ABI.
constexpr int k_sample_s16le = 3;
constexpr int k_stream_record = 2;

using pa_new_fn = void* (*)(const char*, const char*, int, const char*,
                            const char*, const pa_sample_spec_abi*,
                            const void*, const pa_buffer_attr_abi*, int*);
using pa_read_fn = int (*)(void*, void*, std::size_t, int*);
using pa_free_fn = void (*)(void*);
using pa_strerror_fn = const char* (*)(int);

struct pulse_api {
  void* lib = nullptr;
  pa_new_fn create = nullptr;
  pa_read_fn read = nullptr;
  pa_free_fn destroy = nullptr;
  pa_strerror_fn strerror = nullptr;

  bool usable() const {
    return lib != nullptr && create != nullptr && read != nullptr &&
           destroy != nullptr;
  }
};

const pulse_api& load_pulse() {
  static const pulse_api api = [] {
    pulse_api loaded;
    loaded.lib = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
    if (loaded.lib == nullptr) return loaded;
    loaded.create =
        reinterpret_cast<pa_new_fn>(dlsym(loaded.lib, "pa_simple_new"));
    loaded.read = reinterpret_cast<pa_read_fn>(dlsym(loaded.lib, "pa_simple_read"));
    loaded.destroy =
        reinterpret_cast<pa_free_fn>(dlsym(loaded.lib, "pa_simple_free"));
    loaded.strerror =
        reinterpret_cast<pa_strerror_fn>(dlsym(loaded.lib, "pa_strerror"));
    return loaded;
  }();
  return api;
}

std::string pulse_error(int code) {
  const pulse_api& api = load_pulse();
  if (api.strerror == nullptr) return "error " + std::to_string(code);
  return api.strerror(code);
}

/// Loopback of the default output: the monitor device of @DEFAULT_MONITOR@
/// carries exactly what the machine is playing, which is what a remote viewer
/// expects to hear. Pulse resamples to the format we ask for, so the core sees
/// one fixed 48 kHz stereo 16-bit stream even when the card runs at 44.1 kHz.
class pulse_monitor : public audio_source {
 public:
  ~pulse_monitor() override { stop(); }

  bool available() const override { return available_; }
  audio_format format() const override { return format_; }
  std::string backend() const override { return "pulse"; }

  /// Connect once at startup so the welcome only advertises audio when a
  /// monitor really exists. The stream is closed immediately: the capture
  /// thread opens its own when the first viewer subscribes.
  bool probe(std::string& error) {
    const pulse_api& api = load_pulse();
    if (!api.usable()) {
      error = "PulseAudio client library is not installed";
      return false;
    }
    void* stream = nullptr;
    if (!open(stream, error)) return false;
    api.destroy(stream);
    available_ = true;
    return true;
  }

  bool start(sink callback, std::string& error) override {
    if (running_.load()) return true;
    if (!available_) {
      error = "no output monitor to record";
      return false;
    }
    void* stream = nullptr;
    if (!open(stream, error)) return false;
    stream_ = stream;
    sink_ = std::move(callback);
    running_.store(true);
    thread_ = std::thread([this] { run(); });
    return true;
  }

  void stop() override {
    running_.store(false);
    if (thread_.joinable()) thread_.join();
    close_stream();
  }

 private:
  /// One read is one 20 ms packet: small enough that the silence gate and the
  /// quality downmix see a steady rhythm, large enough not to spin on the
  /// socket.
  static std::size_t chunk_bytes(const audio_format& format) {
    return static_cast<std::size_t>(format.sample_rate) *
           static_cast<std::size_t>(format.channels) * 2u / 50u;
  }

  bool open(void*& stream, std::string& error) {
    const pulse_api& api = load_pulse();
    pa_sample_spec_abi spec{};
    spec.format = k_sample_s16le;
    spec.rate = static_cast<uint32_t>(format_.sample_rate);
    spec.channels = static_cast<uint8_t>(format_.channels);
    // Without an explicit fragment size the server hands back whole 100 ms
    // blocks, which adds a third of a second of delay to every spoken word.
    pa_buffer_attr_abi attr{};
    attr.maxlength = 0xFFFFFFFFu;
    attr.fragsize = static_cast<uint32_t>(chunk_bytes(format_));
    int code = 0;
    // "default" as the server and @DEFAULT_MONITOR@ as the device follows the
    // user's current output when they switch it; a plain null device would
    // open the microphone, which is never what a stream wants.
    stream = api.create(nullptr, "moLink host", k_stream_record,
                        "@DEFAULT_MONITOR@", "system audio", &spec, nullptr,
                        &attr, &code);
    if (stream == nullptr) {
      error = "no default output to record: " + pulse_error(code);
      return false;
    }
    return true;
  }

  void close_stream() {
    if (stream_ == nullptr) return;
    load_pulse().destroy(stream_);
    stream_ = nullptr;
  }

  void run() {
    const std::size_t chunk = chunk_bytes(format_);
    std::vector<uint8_t> pcm(chunk);
    const pulse_api& api = load_pulse();
    while (running_.load()) {
      // The server can restart or the sink disappear while a viewer is
      // listening. A short gap is better than losing audio for the session, so
      // reconnect with a backoff instead of stopping.
      if (stream_ == nullptr) {
        std::string open_error;
        if (!open(stream_, open_error)) {
          std::this_thread::sleep_for(
              std::chrono::milliseconds(reopen_delay_ms_));
          reopen_delay_ms_ = std::min(reopen_delay_ms_ * 2u, 2000u);
          continue;
        }
        reopen_delay_ms_ = 250;
      }
      int code = 0;
      if (api.read(stream_, pcm.data(), pcm.size(), &code) != 0) {
        close_stream();
        continue;
      }
      if (running_.load() && sink_) sink_(pcm);
    }
  }

  bool available_ = false;
  audio_format format_;
  sink sink_;
  /// Only the capture thread reopens the stream; stop() joins it before
  /// destroying the last handle, so this needs no lock.
  void* stream_ = nullptr;
  unsigned reopen_delay_ms_ = 250;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace

std::unique_ptr<audio_source> make_pulse_audio_source(std::string& err) {
  auto source = std::make_unique<pulse_monitor>();
  if (!source->probe(err)) return nullptr;
  return source;
}

}  // namespace molink

#endif  // defined(__linux__)
