#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "capture/stream_policy.h"
#include "protocol/frame_packet.h"

namespace molink {

/// The stream decoders one live viewer advertised in its hello.
///
/// A viewer is counted only while it is watching (`intent` wants video and it
/// is not idle); the supervisor builds this from the registry snapshot.
struct viewer_stream_caps {
  bool av1 = false;
  bool h264 = false;
  bool vp9 = false;
  bool vp8 = false;

  bool decodes(stream_choice codec) const {
    switch (codec) {
      case stream_choice::av1:
        return av1;
      case stream_choice::h264:
        return h264;
      case stream_choice::vp9:
        return vp9;
      case stream_choice::vp8:
        return vp8;
      case stream_choice::none:
      default:
        return false;
    }
  }
};

/// The stream encoders this host can run right now, plus AV1's hardware flag.
struct host_stream_caps {
  bool av1 = false;
  bool h264 = false;
  bool vp9 = false;
  bool vp8 = false;
  bool av1_hardware = false;

  bool encodes(stream_choice codec) const {
    switch (codec) {
      case stream_choice::av1:
        return av1;
      case stream_choice::h264:
        return h264;
      case stream_choice::vp9:
        return vp9;
      case stream_choice::vp8:
        return vp8;
      case stream_choice::none:
      default:
        return false;
    }
  }
};

/// The codecs the capture should keep alive for the current viewer set.
///
/// `primary` is the rung the capture encodes first and the one every viewer
/// that can decode it receives; `secondary` serves the viewers the primary
/// cannot. `usable` is true only when the pair covers every live viewer, so a
/// caller that ignores the plan cannot start a stream that leaves someone
/// without a picture.
struct stream_routing {
  stream_choice primary = stream_choice::none;
  stream_choice secondary = stream_choice::none;
  bool usable = false;
};

/// Chooses the stream codecs for the current viewer set.
///
/// The old rule was an intersection: one codec every viewer had to decode, or
/// the host stayed on tiles. That is what made a VP9 viewer joining an H.264
/// session (or the reverse) force a codec switch, a keyframe storm and a
/// frozen picture. The capture now holds two encoders, so the rule is a union
/// with coverage:
///
///  * the best rung any viewer decodes becomes the primary;
///  * one more rung covers the viewers the primary cannot decode;
///  * a rung every viewer shares wins as a single primary (no second encoder);
///  * if no pair covers everyone, the plan is unusable and the picture stays
///    on tiles -- the caller keeps its tiles path for that viewer set.
///
/// `av1_auto` is false when AV1 must not be picked automatically (host setting
/// off, no hardware encoder, or a viewer asked for 4:4:4). A pinned AV1 is
/// still honoured. `explicit_pin` is the strict rule: the pinned codec must be
/// host-encodable and decoded by every viewer, and it is never substituted by
/// another rung.
inline stream_routing plan_stream_routing(
    const std::vector<viewer_stream_caps>& viewers,
    const host_stream_caps& host, bool av1_auto, stream_choice pinned,
    bool explicit_pin) {
  stream_routing plan;
  if (viewers.empty()) return plan;

  const stream_choice order[4] = {stream_choice::av1, stream_choice::vp9,
                                  stream_choice::vp8, stream_choice::h264};
  const auto rung_allowed = [&](stream_choice codec) {
    if (!host.encodes(codec)) return false;
    if (codec == stream_choice::av1) return explicit_pin || av1_auto;
    return true;
  };

  if (explicit_pin) {
    if (pinned == stream_choice::none || !rung_allowed(pinned)) return plan;
    for (const viewer_stream_caps& viewer : viewers) {
      if (!viewer.decodes(pinned)) return plan;
    }
    plan.primary = pinned;
    plan.usable = true;
    return plan;
  }

  for (const stream_choice primary : order) {
    if (!rung_allowed(primary)) continue;
    bool any_viewer = false;
    bool covers_all = true;
    for (const viewer_stream_caps& viewer : viewers) {
      if (viewer.decodes(primary)) {
        any_viewer = true;
      } else {
        covers_all = false;
      }
    }
    if (!any_viewer) continue;
    if (covers_all) {
      // One encoder is enough; a second one would only spend CPU and a
      // hardware session slot for nobody.
      plan.primary = primary;
      plan.usable = true;
      return plan;
    }
    for (const stream_choice secondary : order) {
      if (secondary == primary || !rung_allowed(secondary)) continue;
      bool covers = true;
      for (const viewer_stream_caps& viewer : viewers) {
        if (!viewer.decodes(primary) && !viewer.decodes(secondary)) {
          covers = false;
          break;
        }
      }
      if (!covers) continue;
      plan.primary = primary;
      plan.secondary = secondary;
      plan.usable = true;
      return plan;
    }
  }
  return plan;
}

/// The rung a complete FRAME payload belongs to, from the codec byte in its
/// header. Tiles and unknown values map to `none`: a tile frame is never
/// stream-decoded, and a codec this build does not know must not be handed to
/// a viewer that only advertised the stream rungs.
inline stream_choice payload_stream_choice(uint8_t codec_byte) {
  switch (static_cast<protocol::codec>(codec_byte)) {
    case protocol::codec::av1_stream:
      return stream_choice::av1;
    case protocol::codec::h264_stream:
      return stream_choice::h264;
    case protocol::codec::vp9_stream:
      return stream_choice::vp9;
    case protocol::codec::vp8_stream:
      return stream_choice::vp8;
    default:
      return stream_choice::none;
  }
}

/// What the capture does with the encoders it already runs when the front rung
/// of the ladder changes.
enum class stream_switch_action {
  keep,               ///< the live primary already encodes the wanted rung
  promote_secondary,  ///< the live secondary already encodes it
  rebuild,            ///< neither does: build a new primary
};

/// Decides how the capture reaches @p wanted without paying for a new encoder.
///
/// The viewers under a session move in both directions: a viewer that cannot
/// decode the primary joins and gets the secondary rung, then that viewer's
/// primary neighbour leaves and the secondary becomes the widest rung left.
/// Rebuilding the primary there would re-initialise the codec (up to a second
/// on the CPU VP9/VP8 path) and reset the reference chain of the one viewer
/// that stayed, for a codec it already receives -- a keyframe storm caused by
/// somebody else disconnecting. The secondary encoder is already producing
/// that bitstream, so it is promoted instead and its chain carries on.
///
/// Templated on the codec enum: the capture's ladder uses `video_codec` and
/// the session plan uses `stream_choice`, and both must follow one rule.
///
/// `wanted` is always a real rung (the caller has a non-empty ladder), and
/// @p have_secondary is false once the secondary encoder is gone, so a stale
/// codec name can never resurrect a dead bitstream.
template <typename Codec>
inline stream_switch_action plan_stream_switch(Codec wanted,
                                               Codec live_primary,
                                               bool have_secondary,
                                               Codec secondary_codec) {
  if (wanted == live_primary) return stream_switch_action::keep;
  if (have_secondary && secondary_codec == wanted) {
    return stream_switch_action::promote_secondary;
  }
  return stream_switch_action::rebuild;
}

/// The short wire name of a stream rung, for diagnostics and the stats JSON.
inline const char* stream_choice_name(stream_choice choice) {
  switch (choice) {
    case stream_choice::av1:
      return "av1";
    case stream_choice::h264:
      return "h264";
    case stream_choice::vp9:
      return "vp9";
    case stream_choice::vp8:
      return "vp8";
    case stream_choice::none:
    default:
      return "none";
  }
}

/// True when @p caps can decode a payload carrying @p codec_byte.
inline bool decodes_payload(const viewer_stream_caps& caps, uint8_t codec_byte) {
  return caps.decodes(payload_stream_choice(codec_byte));
}

/// Index of the payload one viewer should take: 0 is the primary, 1..count-1
/// are the variants below it, -1 means "none of them".
///
/// The primary is checked first. A frame that carries a variant for another
/// viewer's codec must still reach the viewer that can decode the primary, or
/// that viewer falls back to tiles whenever a second viewer with a different
/// codec joins — and the primary encoder's work is wasted.
///
/// @p codec_at maps an index to the codec byte of that payload. This keeps the
/// selection free of `captured_frame` (no capture header, no allocation), so
/// the send path and the routing test exercise the same code.
template <typename CodecAt>
inline int choose_payload_index(const viewer_stream_caps& caps, int count,
                                CodecAt codec_at) {
  for (int i = 0; i < count; ++i) {
    if (decodes_payload(caps, codec_at(i))) return i;
  }
  return -1;
}

}  // namespace molink
