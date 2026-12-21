#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace molink {

/// One bitstream the video pipeline can produce.
///
/// The capture picks a rung from this ladder per frame: rectangles as AV1
/// patches over a tile base image, or a low-delay stream of whole screens in
/// AV1 or H.264. Tiles and JPEG are not encoders -- they are the fallback the
/// transport always has.
enum class video_codec : uint8_t {
  av1_patches,  ///< intra-only AV1 rectangles over a tile base image
  av1_stream,   ///< low-delay AV1 stream: keyframe, then P frames
  h264_stream,  ///< low-delay H.264 stream: keyframe, then P frames
  vp9_stream,   ///< low-delay VP9 stream (libvpx, CPU)
  vp8_stream,   ///< low-delay VP8 stream (libvpx, CPU)
};

inline const char* video_codec_name(video_codec codec) {
  switch (codec) {
    case video_codec::av1_patches:
      return "av1-patches";
    case video_codec::av1_stream:
      return "av1-stream";
    case video_codec::h264_stream:
      return "h264-stream";
    case video_codec::vp9_stream:
      return "vp9-stream";
    case video_codec::vp8_stream:
      return "vp8-stream";
  }
  return "unknown";
}

/// What one encoder backend can produce on this machine.
///
/// This is the list a settings page (or a log line) can show: which backend is
/// present, whether it is hardware, and which rungs of the ladder it covers.
struct video_encoder_backend {
  std::string id;    ///< "gpu-nvenc" | "cpu-svt"
  std::string name;  ///< human-readable, e.g. "GPU · NVIDIA NVENC"
  bool hardware = false;
  bool available = false;
  bool av1_patches = false;
  bool av1_stream = false;
  bool h264_stream = false;
  bool vp9_stream = false;
  bool vp8_stream = false;
  /// True when the stream this backend produces keeps full 4:4:4 chroma. Every
  /// encoder in this tree converts to 4:2:0; a backend that can carry 4:4:4
  /// sets this so a 4:4:4 preset stays on the video stream instead of being
  /// pushed onto tiles.
  bool chroma444_stream = false;
  std::string detail;
};

/// The common shape of every encoder the capture can drive (Phase 3).
///
/// The two concrete interfaces below (`av1_encoder` for rectangles,
/// `av1_stream_encoder` for streams) predate this type; both now derive from
/// it, so a backend can be described and chosen without the capture knowing
/// which half it implements. Backends implement the half they have and leave
/// the other returning false.
class video_encoder {
 public:
  virtual ~video_encoder() = default;

  /// The bitstream this encoder produces.
  virtual video_codec codec() const = 0;

  /// True when the pixels never touch the CPU (NVENC today).
  virtual bool hardware() const { return false; }

  /// Encodes one rectangle as a standalone picture (the patch path).
  /// `qp` is the codec's constant quantiser, `out` receives the packet.
  virtual bool encode_intra(const uint8_t* bgra, std::size_t stride, int width,
                            int height, int qp, std::vector<uint8_t>& out,
                            std::string& error) {
    (void)bgra;
    (void)stride;
    (void)width;
    (void)height;
    (void)qp;
    (void)out;
    error = std::string(video_codec_name(codec())) +
            ": this backend has no intra encoder";
    return false;
  }

  /// Encodes one full-screen frame of a low-delay stream. `out` may stay
  /// empty while the encoder holds a picture; `out_keyframe` says whether the
  /// packet it did produce starts a decodable chain.
  virtual bool encode_stream(const uint8_t* bgra, std::size_t stride, int width,
                             int height, int qp, bool keyframe,
                             std::vector<uint8_t>& out, bool& out_keyframe,
                             std::string& error) {
    (void)bgra;
    (void)stride;
    (void)width;
    (void)height;
    (void)qp;
    (void)keyframe;
    (void)out;
    (void)out_keyframe;
    error = std::string(video_codec_name(codec())) +
            ": this backend has no stream encoder";
    return false;
  }
};

/// The rungs the capture may use for this viewer set, best first.
///
/// A stream beats patches (a moving picture costs a fraction of the bytes).
/// The caller walks this list and takes the first codec the host can encode.
/// Rungs in the order the product wants them: AV1 > VP9 > VP8 > H.264, then
/// tiles. Compression quality wins over hardware acceleration -- a CPU VP9
/// stream is smaller than a hardware H.264 one, so VP9 outranks H.264 -- and
/// tiles are the last resort when no stream codec is usable.
inline std::vector<video_codec> video_ladder(bool av1_stream_ok,
                                             bool h264_stream_ok,
                                             bool av1_patches_ok,
                                             bool vp9_stream_ok = false,
                                             bool vp8_stream_ok = false) {
  std::vector<video_codec> ladder;
  if (av1_stream_ok) ladder.push_back(video_codec::av1_stream);
  if (vp9_stream_ok) ladder.push_back(video_codec::vp9_stream);
  if (vp8_stream_ok) ladder.push_back(video_codec::vp8_stream);
  if (h264_stream_ok) ladder.push_back(video_codec::h264_stream);
  if (av1_patches_ok) ladder.push_back(video_codec::av1_patches);
  return ladder;
}

/// Encoder backends present in this build and on this machine.
std::vector<video_encoder_backend> video_encoder_backends();

/// The stream ladder a host can run by itself, in product preference order
/// (AV1 > VP9 > VP8 > H.264). Used when `video_mode=stream` is pinned before
/// the session supervisor has a viewer plan (no hello yet, an old viewer that
/// did not declare decoders, or the first-tick race): falling back to tiles
/// there contradicts "仅使用视频流". AV1 only joins when the host switch is on
/// and an available backend can actually encode it.
inline std::vector<video_codec> host_fallback_stream_ladder(
    bool av1_enabled, const std::vector<video_encoder_backend>& backends) {
  bool av1 = false;
  bool h264 = false;
  bool vp9 = false;
  bool vp8 = false;
  for (const video_encoder_backend& backend : backends) {
    if (!backend.available) continue;
    av1 = av1 || backend.av1_stream;
    h264 = h264 || backend.h264_stream;
    vp9 = vp9 || backend.vp9_stream;
    vp8 = vp8 || backend.vp8_stream;
  }
  std::vector<video_codec> ladder;
  if (av1_enabled && av1) ladder.push_back(video_codec::av1_stream);
  if (vp9) ladder.push_back(video_codec::vp9_stream);
  if (vp8) ladder.push_back(video_codec::vp8_stream);
  if (h264) ladder.push_back(video_codec::h264_stream);
  return ladder;
}

/// Assembles the ladder capture will walk for one frame.
///
/// The supervisor's allowed bits are the first choice. In stream-only mode
/// (`stream_always` or `stream_fallback`) an empty allowed set never means
/// tiles: the host's own backend ladder is used instead, independent of which
/// of the two flags the capture thread happened to read first. Only a host
/// with no stream encoder at all yields an empty ladder, which is the one
/// case where capture rolls the switch back once and stays put.
inline std::vector<video_codec> choose_stream_ladder(
    const std::vector<video_codec>& allowed, bool stream_fallback,
    bool stream_always, const std::vector<video_codec>& host_ladder,
    bool forced_or_secure) {
  if (!allowed.empty()) return allowed;
  if ((stream_fallback || stream_always) && !host_ladder.empty()) {
    return host_ladder;
  }
  if (forced_or_secure) {
    return video_ladder(/*av1_stream_ok=*/false, /*h264_stream_ok=*/true,
                        /*av1_patches_ok=*/false, /*vp9_stream_ok=*/true,
                        /*vp8_stream_ok=*/false);
  }
  return {};
}

/// True when an available stream backend can carry 4:4:4 chroma. This is the
/// capability the preset resolver probes before it allows "444 + video
/// stream"; when it is false a 4:4:4 request becomes 4:2:0, not tiles.
inline bool video_stream_supports_444() {
  for (const video_encoder_backend& backend : video_encoder_backends()) {
    if (backend.available && backend.chroma444_stream) return true;
  }
  return false;
}

}  // namespace molink
