// Opus on Windows waits until the library travels with the installer. The
// callers only need to know that it is not here: `opus_available()` stays false
// and the audio hub keeps sending PCM, so a Windows host behaves exactly as it
// did before the encoder existed.

#if defined(_WIN32)

#include "audio/opus_encoder.h"

namespace molink {

bool opus_available() { return false; }

bool opus_supports(const audio_format& format) {
  (void)format;
  return false;
}

int opus_bitrate_for(int channels) { return channels >= 2 ? 64000 : 32000; }

std::unique_ptr<opus_encoder> make_opus_encoder(const audio_format& format,
                                                int bitrate, std::string& err) {
  (void)format;
  (void)bitrate;
  err = "opus is not bundled on this platform";
  return nullptr;
}

}  // namespace molink

#endif  // _WIN32
