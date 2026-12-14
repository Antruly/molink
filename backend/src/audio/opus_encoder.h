#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "audio/audio.h"

namespace molink {

/// Opus encoding of the hub's PCM stream.
///
/// libopus is opened at runtime, like libpulse: build machines and headless
/// hosts do not carry the headers, and a core that cannot find the library has
/// to keep streaming plain PCM instead of failing to start. A viewer that never
/// asks for Opus therefore sees exactly the bytes it saw before.
class opus_encoder {
 public:
  virtual ~opus_encoder() = default;

  /// Samples per channel in one packet (20 ms at the hub's rate).
  virtual int frame_samples() const = 0;
  /// Target bitrate the encoder was opened with, bits per second.
  virtual int bitrate() const = 0;
  /// "libopus 1.6.1" — the startup line reports what answered.
  virtual std::string backend() const = 0;

  /// Encodes every complete 20 ms frame in @p pcm and appends one packet per
  /// frame to @p packets. A partial frame is carried to the next call, so the
  /// capture backend may hand over buffers of any size.
  virtual void encode(const int16_t* pcm, std::size_t samples,
                      std::vector<std::vector<uint8_t>>& packets) = 0;
  /// Drops the pending partial frame, so a stream that resumes after the
  /// silence gate does not begin with samples from before the gap.
  virtual void reset() = 0;
};

/// True when libopus was found. The encoder still rejects a format Opus cannot
/// represent; callers keep the PCM path in that case too.
bool opus_available();

/// True when Opus can represent @p format: 8/12/16/24/48 kHz and one or two
/// 16-bit channels. Backends answer from their own library.
bool opus_supports(const audio_format& format);

/// Bitrate chosen for a channel count: 64 kbps stereo, 32 kbps mono. That is
/// about a sixth of the 24 kHz mono PCM the balanced profile sends.
int opus_bitrate_for(int channels);

/// Opens an encoder for @p format. Returns nullptr and fills @p err when the
/// library is missing or the rate/channels are not an Opus configuration.
std::unique_ptr<opus_encoder> make_opus_encoder(const audio_format& format,
                                                int bitrate, std::string& err);

}  // namespace molink
