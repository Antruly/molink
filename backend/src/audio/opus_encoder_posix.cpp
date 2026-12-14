// libopus, resolved with dlopen for the same reasons libpulse is: no -dev
// package on build machines, and a core without the library must still start.
//
// Only this translation unit names the POSIX loader; the Windows build compiles
// opus_encoder_win32.cpp instead, which answers "unavailable" until Opus is
// vendored into the Windows kit.

#if !defined(_WIN32)

#include "audio/opus_encoder.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace molink {
namespace {

// Application and request identifiers from opus_defines.h. They are part of the
// library's ABI and have not changed since 1.0, but the headers are not on every
// build machine, so the few constants the encoder needs are spelled here.
constexpr int kApplicationAudio = 2049;
constexpr int kSetBitrate = 4002;
constexpr int kGetBitrate = 4003;
constexpr int kSetComplexity = 4010;
constexpr int kSetSignal = 4024;
constexpr int kSignalMusic = 3001;
constexpr int kFrameMs = 20;
constexpr int kMaxPacketPerChannel = 1275;

using create_fn = void* (*)(int32_t rate, int channels, int application,
                            int* error);
using encode_fn = int (*)(void* state, const int16_t* pcm, int frame_size,
                          unsigned char* data, int32_t max_bytes);
// Variadic: every request the encoder takes after the id is an int.
using ctl_fn = int (*)(void* state, int request, ...);
using destroy_fn = void (*)(void* state);
using error_fn = const char* (*)(int error);
using version_fn = const char* (*)(void);

struct opus_api {
  void* library = nullptr;
  create_fn create = nullptr;
  encode_fn encode = nullptr;
  ctl_fn ctl = nullptr;
  destroy_fn destroy = nullptr;
  error_fn strerror = nullptr;
  version_fn version = nullptr;

  bool complete() const {
    return create != nullptr && encode != nullptr && ctl != nullptr &&
           destroy != nullptr && strerror != nullptr;
  }
};

/// One handle for the process. Thread-safe on first use; the library stays
/// loaded for the life of the process, like the pulse handle.
const opus_api& api() {
  static const opus_api loaded = [] {
    opus_api out;
    // .so.0 first: the runtime package always ships the versioned soname.
    for (const char* name :
         {"libopus.so.0", "libopus.so", "libopus.0.dylib", "libopus.dylib"}) {
      out.library = dlopen(name, RTLD_NOW | RTLD_LOCAL);
      if (out.library != nullptr) break;
    }
    if (out.library == nullptr) return out;
    out.create = reinterpret_cast<create_fn>(
        dlsym(out.library, "opus_encoder_create"));
    out.encode = reinterpret_cast<encode_fn>(
        dlsym(out.library, "opus_encode"));
    out.ctl = reinterpret_cast<ctl_fn>(dlsym(out.library, "opus_encoder_ctl"));
    out.destroy = reinterpret_cast<destroy_fn>(
        dlsym(out.library, "opus_encoder_destroy"));
    out.strerror = reinterpret_cast<error_fn>(
        dlsym(out.library, "opus_strerror"));
    out.version = reinterpret_cast<version_fn>(
        dlsym(out.library, "opus_get_version_string"));
    if (!out.complete()) {
      dlclose(out.library);
      out = opus_api{};
    }
    return out;
  }();
  return loaded;
}

/// Opus accepts 8/12/16/24/48 kHz input and one or two channels.
bool format_supported(const audio_format& format) {
  if (format.channels < 1 || format.channels > 2) return false;
  if (format.bits != 16) return false;
  switch (format.sample_rate) {
    case 8000:
    case 12000:
    case 16000:
    case 24000:
    case 48000:
      return true;
    default:
      return false;
  }
}

class posix_opus_encoder final : public opus_encoder {
 public:
  posix_opus_encoder(const opus_api& api, void* state, audio_format format,
                     int bitrate, std::string backend)
      : api_(api),
        state_(state),
        format_(format),
        bitrate_(bitrate),
        backend_(std::move(backend)) {}

  ~posix_opus_encoder() override {
    if (state_ != nullptr) api_.destroy(state_);
  }

  int frame_samples() const override {
    return format_.sample_rate * kFrameMs / 1000;
  }
  int bitrate() const override { return bitrate_; }
  std::string backend() const override { return backend_; }

  void encode(const int16_t* pcm, std::size_t samples,
              std::vector<std::vector<uint8_t>>& packets) override {
    if (pcm == nullptr || samples == 0) return;
    pending_.insert(pending_.end(), pcm, pcm + samples);
    const int per_channel = frame_samples();
    const std::size_t frame_samples =
        static_cast<std::size_t>(per_channel) *
        static_cast<std::size_t>(format_.channels);
    while (pending_.size() >= frame_samples) {
      std::vector<uint8_t> packet(static_cast<std::size_t>(
          kMaxPacketPerChannel * format_.channels));
      const int bytes = api_.encode(state_, pending_.data(), per_channel,
                                    packet.data(),
                                    static_cast<int32_t>(packet.size()));
      if (bytes <= 0) {
        // A refused frame must not wedge the stream: drop the samples and let
        // the next one start clean.
        std::fprintf(stderr, "audio: opus encode failed: %s\n",
                     api_.strerror(bytes));
        pending_.clear();
        return;
      }
      packet.resize(static_cast<std::size_t>(bytes));
      packets.push_back(std::move(packet));
      pending_.erase(pending_.begin(),
                     pending_.begin() + static_cast<std::ptrdiff_t>(
                                            frame_samples));
    }
  }

  void reset() override { pending_.clear(); }

 private:
  const opus_api& api_;
  void* state_ = nullptr;
  audio_format format_;
  int bitrate_ = 0;
  std::string backend_;
  std::vector<int16_t> pending_;
};

}  // namespace

bool opus_available() { return api().complete(); }

bool opus_supports(const audio_format& format) {
  return format_supported(format);
}

int opus_bitrate_for(int channels) {
  return channels >= 2 ? 64000 : 32000;
}

std::unique_ptr<opus_encoder> make_opus_encoder(const audio_format& format,
                                                int bitrate, std::string& err) {
  const opus_api& lib = api();
  if (!lib.complete()) {
    err = "libopus is not installed";
    return nullptr;
  }
  if (!format_supported(format)) {
    err = "opus cannot encode " + std::to_string(format.sample_rate) + " Hz/" +
          std::to_string(format.channels) + " ch";
    return nullptr;
  }
  int error = 0;
  void* state = lib.create(format.sample_rate, format.channels,
                           kApplicationAudio, &error);
  if (state == nullptr || error != 0) {
    err = std::string("opus_encoder_create: ") + lib.strerror(error);
    return nullptr;
  }
  const int wanted = bitrate > 0 ? bitrate : opus_bitrate_for(format.channels);
  // VBR is the library default; music signal keeps loopback audio from being
  // tuned for speech, which is what made early attempts sound dull.
  lib.ctl(state, kSetBitrate, wanted);
  lib.ctl(state, kSetComplexity, 5);
  lib.ctl(state, kSetSignal, kSignalMusic);
  int applied = 0;
  if (lib.ctl(state, kGetBitrate, &applied) == 0 && applied > 0) {
    bitrate = applied;
  } else {
    bitrate = wanted;
  }
  const char* version = lib.version != nullptr ? lib.version() : nullptr;
  std::string backend = version != nullptr && version[0] != '\0'
                            ? std::string("libopus ") + version
                            : std::string("libopus");
  return std::make_unique<posix_opus_encoder>(lib, state, format, bitrate,
                                              std::move(backend));
}

}  // namespace molink

#endif  // !_WIN32
