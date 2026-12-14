#include "viewer_capabilities.h"

namespace molink {

namespace {

using uvcpp::uvcpp_json;

/// Reads a boolean only when the key is present and typed as a boolean. A
/// string `"true"` or a number is not a capability claim, so it falls through
/// to the next spelling instead of being guessed at.
bool bool_at(const uvcpp_json& object, const char* key) {
  const auto it = object.find(key);
  return it != object.end() && it->is_boolean() && it->get<bool>();
}

/// ORs the flat spellings of one capability. `av1_stream`/`av1_native` and
/// `tile_deflate`/`tile-deflate` are aliases, so either one being true counts.
bool flat_any(const uvcpp_json& hello,
              std::initializer_list<const char*> keys) {
  for (const char* key : keys) {
    if (bool_at(hello, key)) return true;
  }
  return false;
}

const uvcpp_json* object_at(const uvcpp_json& object, const char* key) {
  const auto it = object.find(key);
  if (it == object.end() || !it->is_object()) return nullptr;
  return &*it;
}

}  // namespace

viewer_capabilities read_viewer_capabilities(const uvcpp_json& hello) {
  viewer_capabilities caps;
  const uvcpp_json* video = nullptr;
  const uvcpp_json* clipboard = nullptr;
  const uvcpp_json* audio = nullptr;
  if (const uvcpp_json* object = object_at(hello, "capabilities")) {
    caps.nested_object = true;
    video = object_at(*object, "video");
    clipboard = object_at(*object, "clipboard");
    audio = object_at(*object, "audio");
  }

  const auto pick = [&](const uvcpp_json* group, const char* key,
                        std::initializer_list<const char*> flat_keys) {
    if (group != nullptr) {
      const auto it = group->find(key);
      if (it != group->end() && it->is_boolean()) return it->get<bool>();
    }
    return flat_any(hello, flat_keys);
  };

  caps.h264 = pick(video, "h264", {"h264_stream"});
  caps.vp9 = pick(video, "vp9", {"vp9_stream"});
  caps.vp8 = pick(video, "vp8", {"vp8_stream"});
  caps.av1 = pick(video, "av1", {"av1"});
  caps.av1_stream =
      pick(video, "av1_stream", {"av1_stream", "av1_native"});
  caps.webrtc = pick(video, "webrtc", {"webrtc"});
  caps.seq_clock = pick(video, "seq_clock", {"seq_clock"});
  caps.tile_deflate =
      pick(video, "tile_deflate", {"tile_deflate", "tile-deflate"});
  caps.video_push = pick(video, "video_push", {"video_push"});
  caps.frame_ack = pick(video, "frame_ack", {"frame_ack"});
  caps.clipboard_stream =
      pick(clipboard, "stream", {"clipboard_stream"});
  caps.clipboard_pull = pick(clipboard, "pull", {"clipboard_pull"});
  caps.clipboard_ack = pick(clipboard, "ack", {"clipboard_ack"});
  caps.audio_opus = pick(audio, "opus", {"audio_opus"});
  return caps;
}

uvcpp_json viewer_capabilities_json(const viewer_capabilities& caps) {
  uvcpp_json out;
  out["seq_clock"] = caps.seq_clock;
  out["tile_deflate"] = caps.tile_deflate;
  out["video_push"] = caps.video_push;
  out["h264"] = caps.h264;
  out["vp9"] = caps.vp9;
  out["vp8"] = caps.vp8;
  out["av1"] = caps.av1;
  out["av1_stream"] = caps.av1_stream;
  out["webrtc"] = caps.webrtc;
  out["frame_ack"] = caps.frame_ack;
  out["clipboard_stream"] = caps.clipboard_stream;
  out["clipboard_pull"] = caps.clipboard_pull;
  out["clipboard_ack"] = caps.clipboard_ack;
  out["audio_opus"] = caps.audio_opus;
  return out;
}

}  // namespace molink
