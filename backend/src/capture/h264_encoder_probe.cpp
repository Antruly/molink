#include "capture/h264_encoder_probe.h"

#include <algorithm>

namespace molink {

h264_encoder_tier h264_encoder_tier_for(const std::string& id) {
  if (id == "gpu-nvenc") return h264_encoder_tier::nvenc;
  if (id == "gpu-vaapi") return h264_encoder_tier::vaapi;
  return h264_encoder_tier::software;
}

std::vector<video_encoder_backend> probe_h264_encoders(
    const std::vector<video_encoder_backend>& detected) {
  std::vector<video_encoder_backend> usable;
  usable.reserve(detected.size());
  for (const video_encoder_backend& backend : detected) {
    // An entry the platform could not start is not a choice: listing it would
    // make the capture try a dead encoder on every session.
    if (backend.available && backend.h264_stream) usable.push_back(backend);
  }
  // Stable so devices inside one tier keep the platform's own order.
  std::stable_sort(usable.begin(), usable.end(),
                   [](const video_encoder_backend& a,
                      const video_encoder_backend& b) {
                     return h264_encoder_tier_for(a.id) <
                            h264_encoder_tier_for(b.id);
                   });
  return usable;
}

}  // namespace molink
