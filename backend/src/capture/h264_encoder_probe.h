#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "capture/video_encoder.h"

namespace molink {

/// Where an H.264 encoder sits on the Linux preference ladder.
///
/// The order is fixed by how the encoders behave on a desktop stream: NVENC
/// and VA-API keep the pixels on the GPU, and NVENC is the path this tree
/// already has; VA-API is the Linux hardware fallback for machines without an
/// NVIDIA card. A CPU encoder is the last resort -- it always works, but it
/// costs cores and cannot keep a moving 1080p screen as cheap.
enum class h264_encoder_tier : uint8_t {
  nvenc = 0,
  vaapi = 1,
  software = 2,
};

/// The tier a backend id belongs to. The ids are the stable strings
/// `video_encoder_backends()` publishes: "gpu-nvenc" and "gpu-vaapi" are the
/// hardware encoders; any other id that offers H.264 is treated as the CPU
/// fallback (today there is no software H.264 backend, but the probe must
/// order one the moment a build adds it).
h264_encoder_tier h264_encoder_tier_for(const std::string& id);

/// Orders the H.264 encoders among `detected`, best first:
/// NVENC -> VAAPI -> software.
///
/// `detected` is what the platform probe already found; this function does
/// not touch hardware itself, so it is pure and unit-testable without a GPU.
/// Backends that are not available, or that do not produce an H.264 stream,
/// are dropped. The result keeps the input order within one tier, so two
/// NVIDIA cards stay in the order the platform listed them.
std::vector<video_encoder_backend> probe_h264_encoders(
    const std::vector<video_encoder_backend>& detected);

}  // namespace molink
