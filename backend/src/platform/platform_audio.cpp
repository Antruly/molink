#include "platform/platform.h"

#include <memory>
#include <string>

#include "audio/audio.h"
#include "audio/voice.h"

namespace molink::platform {

std::unique_ptr<audio_source> make_audio(std::string& error) {
#if defined(_WIN32)
  return make_wasapi_audio_source(error);
#elif defined(__linux__)
  return make_pulse_audio_source(error);
#else
  // macOS has no loopback capture yet; a CoreAudio tap is the M3 slice.
  error = "audio capture is not implemented on this platform";
  return nullptr;
#endif
}

std::unique_ptr<voice_engine> make_voice(std::string& error) {
#if defined(_WIN32)
  return make_wasapi_voice_engine(error);
#else
  error = "voice calls are not implemented on this platform";
  return nullptr;
#endif
}

}  // namespace molink::platform
