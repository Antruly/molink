#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "capture/stream_routing.h"

namespace molink {

/// The three host video paths.
///
/// "stream" is the default: it pins the low-delay stream, but the toolbar can
/// still switch to tiles by hand. "tiles" never streams, and "auto" lets
/// capture's stream_policy follow the content: tiles for a still desktop, the
/// stream once enough of the screen keeps moving. "mixed" was the old name
/// for the adaptive path and loads as "auto"; an unknown value does the same
/// instead of silently pinning tiles.
inline std::string normalize_video_mode(const std::string& value) {
  if (value == "stream") return "stream";
  if (value == "tiles") return "tiles";
  return "auto";
}

/// True for the four real stream encoders. "auto" and "tiles" are modes, not
/// encoders: "auto" lets the adaptive policy choose, "tiles" is the explicit
/// never-stream choice.
inline bool is_explicit_stream_codec(const std::string& value) {
  return value == "av1" || value == "h264" || value == "vp9" ||
         value == "vp8";
}

/// Whether the host should force the stream rather than feed the adaptive
/// policy. A "stream" video mode does that, unless the viewer explicitly
/// picked "tiles" in the toolbar: that choice is a manual override, not an
/// automatic switch, so it must win over the default mode. Auto and tiles
/// leave stream_always_ false, so capture.cpp feeds every frame to
/// stream_policy_.note() and the hysteresis decides.
///
/// An explicitly chosen encoder is stronger than either: the user asked for
/// VP9 (or AV1/H.264/VP8), so the adaptive policy may not hand the picture
/// back to tiles just because the screen went still, a drag is in flight or
/// the send queue is backed up. That is what makes the settings choice stick.
inline bool stream_always_for(const std::string& video_mode,
                              const std::string& preference) {
  if (is_explicit_stream_codec(preference)) return true;
  if (preference == "tiles") return false;
  return normalize_video_mode(video_mode) == "stream";
}

/// True when the explicit encoder locks the stream path: no automatic exit
/// to tiles, regardless of movement, dragging, back-pressure or an encoder
/// that misses its frame budget.
inline bool stream_locked_for(const std::string& preference) {
  return is_explicit_stream_codec(preference);
}

/// True when the capture must use the host's own stream backend ladder if the
/// supervisor's viewer plan is not ready yet. "仅使用视频流" with the auto
/// codec is a product promise to never show tiles: an old viewer, a hello
/// that races the first tick or an idle-capability reset must not drop the
/// picture to tiles. An explicitly pinned encoder is strict (it never
/// substitutes another rung) and "tiles" always wins, so neither uses this.
inline bool stream_fallback_for(const std::string& video_mode,
                                const std::string& preference) {
  if (preference == "tiles" || is_explicit_stream_codec(preference)) {
    return false;
  }
  return normalize_video_mode(video_mode) == "stream";
}

/// True when the host is pinned to the video stream: `video_mode=stream` and
/// the user did not explicitly choose "tiles". Unlike stream_fallback_for
/// this also covers an explicitly pinned encoder: "仅使用视频流" is a promise
/// that the host never hands the picture back to tiles, even while the
/// supervisor has no viewer plan (no hello, a stale idle peer, a 4:4:4
/// request) or an explicit encoder is unavailable. The toolbar's manual
/// "tiles" choice still wins for that viewer's own session.
inline bool stream_only_for(const std::string& video_mode,
                            const std::string& preference) {
  if (preference == "tiles") return false;
  return normalize_video_mode(video_mode) == "stream";
}

/// Every stream encoder in this tree produces 4:2:0. Picking one therefore
/// wins over a 4:4:4 (truecolour) request: the colour depth is reduced to
/// 4:2:0 instead of silently dropping the video stream.
inline bool stream_codec_forces_420(const std::string& preference) {
  return is_explicit_stream_codec(preference);
}

inline bool effective_no_subsampling(bool requested,
                                     const std::string& preference) {
  return requested && !is_explicit_stream_codec(preference);
}

/// The supervisor's per-tick codec-gate verdict. Kept pure so the "stream mode
/// never produces an empty allowed set" rule is covered without a live
/// capture source.
struct stream_gate_result {
  bool pinned_stream_mode = false;
  bool explicit_codec = false;
  bool no_subsampling_effective = false;
  bool codec_available = true;
  bool stream_allowed = false;
  bool declared_without_plan = false;
  bool fallback = false;
  stream_choice stream = stream_choice::none;
  bool keep_av1 = false;
  bool keep_vp9 = false;
  bool keep_vp8 = false;
  bool keep_h264 = false;
  stream_routing plan;

  bool has_keep() const {
    return keep_av1 || keep_vp9 || keep_vp8 || keep_h264;
  }
};

/// Evaluates one supervisor tick.
///
/// In stream-only mode the gate never emits an empty allowed set:
///  * stream_allowed stays on regardless of plan/no_subsampling;
///  * a 4:4:4 request does not park the plan at unusable (the stream is
///    4:2:0 and the viewer is told so);
///  * when there is no stream plan (no viewers, undeclared viewer codecs or a
///    coverage conflict) every encoder this host can run is kept, and the
///    host fallback ladder is enabled so capture keeps producing video.
/// Non-stream modes keep the old behaviour: an unusable plan clears every
/// encoder and stays on tiles.
inline stream_gate_result evaluate_stream_gate(
    const std::string& video_mode, const std::string& preference,
    const std::vector<viewer_stream_caps>& viewers,
    const host_stream_caps& host, bool av1_enabled, bool av1_auto, bool live,
    int viewer_count, bool no_subsampling, bool secure_desktop) {
  stream_gate_result out;
  out.explicit_codec = is_explicit_stream_codec(preference);
  out.pinned_stream_mode = stream_only_for(video_mode, preference);
  out.no_subsampling_effective =
      effective_no_subsampling(no_subsampling, preference) &&
      !out.pinned_stream_mode;
  stream_choice pinned = stream_choice::none;
  if (preference == "av1" && av1_enabled && host.av1) {
    pinned = stream_choice::av1;
  } else if (preference == "h264" && host.h264) {
    pinned = stream_choice::h264;
  } else if (preference == "vp9" && host.vp9) {
    pinned = stream_choice::vp9;
  } else if (preference == "vp8" && host.vp8) {
    pinned = stream_choice::vp8;
  }
  out.codec_available = !out.explicit_codec || pinned != stream_choice::none;
  if (out.explicit_codec) {
    if (pinned != stream_choice::none) {
      out.plan = plan_stream_routing(viewers, host, false, pinned,
                                     /*explicit_pin=*/true);
    }
  } else if (!out.no_subsampling_effective) {
    out.plan = plan_stream_routing(viewers, host, av1_auto,
                                   stream_choice::none, false);
  }
  bool any_declared = false;
  bool any_legacy = false;
  for (const viewer_stream_caps& caps : viewers) {
    if (caps.av1 || caps.h264 || caps.vp9 || caps.vp8) {
      any_declared = true;
    } else {
      any_legacy = true;
    }
  }
  // A coverage conflict is "every live viewer declared decoders and this host
  // cannot cover them". A viewer that declared nothing (legacy page, decoder
  // probe not reported yet) takes the primary stream rung, so a plan that
  // only misses that viewer is not a conflict.
  out.declared_without_plan =
      live && any_declared && !out.plan.usable && !any_legacy;
  out.stream_allowed =
      secure_desktop || out.explicit_codec ||
      (normalize_video_mode(video_mode) != "tiles" && preference != "tiles") ||
      out.pinned_stream_mode;
  if (live && viewer_count > 0 && out.stream_allowed && out.plan.usable) {
    out.stream = out.plan.primary;
  }
  if (out.stream != stream_choice::none) {
    const stream_choice kept[2] = {out.plan.primary, out.plan.secondary};
    for (const stream_choice codec : kept) {
      switch (codec) {
        case stream_choice::av1:
          out.keep_av1 = true;
          break;
        case stream_choice::vp9:
          out.keep_vp9 = true;
          break;
        case stream_choice::vp8:
          out.keep_vp8 = true;
          break;
        case stream_choice::h264:
          out.keep_h264 = true;
          break;
        case stream_choice::none:
          break;
      }
    }
  } else if (out.pinned_stream_mode && !out.declared_without_plan) {
    // Keep every encoder this machine can actually run (AV1 also respects the
    // host switch) when the plan is missing rather than conflicted: no hello
    // codec flags yet, an idle viewer dropped from the registry or a 4:4:4
    // request. The capture then walks the host fallback ladder instead of
    // settling on tiles.
    //
    // A viewer that did declare decoders and still has no usable plan is a
    // coverage conflict (it asked for a codec this host cannot encode). Handing
    // it a stream in another codec leaves it with a picture it cannot decode,
    // so that case keeps the tiles fallback. The secure desktop cannot fall
    // back to tiles and keeps the whole host ladder.
    out.keep_av1 = av1_enabled && host.av1;
    out.keep_vp9 = host.vp9;
    out.keep_vp8 = host.vp8;
    out.keep_h264 = host.h264;
  }
  out.fallback =
      out.pinned_stream_mode && (!out.declared_without_plan || secure_desktop);
  return out;
}

/// Whether a viewer's `stream-codec` toolbar message is host-global or scoped
/// to that session. In stream-only mode the toolbar "平铺" choice belongs to
/// the viewer that clicked it: it must not rewrite the host's saved
/// `stream_codec`, nor pull every other viewer back to tiles.
struct viewer_stream_codec_update {
  bool apply_global = true;
  bool session_tiles = false;
};

inline viewer_stream_codec_update resolve_viewer_stream_codec(
    const std::string& video_mode, const std::string& host_preference,
    const std::string& value) {
  viewer_stream_codec_update out;
  const bool host_streams =
      normalize_video_mode(video_mode) == "stream" &&
      host_preference != "tiles";
  if (host_streams) {
    out.apply_global = false;
    out.session_tiles = value == "tiles";
  }
  return out;
}

struct stream_codec_capabilities {
  bool av1 = false;
  bool vp9 = false;
  bool vp8 = false;
  bool h264 = false;
};

/// Whether the WebRTC video track can carry a picture at all.
///
/// The RTP track is H.264-only: `rtc_session` adds one H.264 codec to the SDP
/// and packetizes NVENC's Annex-B output. A build that carries the media stack
/// but has no H.264 stream encoder would offer a peer that connects and then
/// stays black, so `welcome.webrtc` answers this question -- "a track with
/// pictures will be offered" -- rather than "libdatachannel was linked in".
inline bool rtc_track_usable(bool media_stack, bool host_h264_stream) {
  return media_stack && host_h264_stream;
}

/// The `stream_codecs` list the welcome publishes. Every mode advertises
/// "tiles": it is both the still-screen fallback in auto mode and the manual
/// "平铺" choice the toolbar keeps offering even while the host defaults to
/// the stream. Stream modes list their encoders first; tiles-only mode lists
/// just "tiles". Order is the codec preference order, with "tiles" last.
inline std::vector<std::string> advertised_stream_codecs(
    const std::string& video_mode, const stream_codec_capabilities& host,
    const stream_codec_capabilities& viewer) {
  const std::string mode = normalize_video_mode(video_mode);
  std::vector<std::string> codecs;
  if (mode != "tiles") {
    if (host.av1 && viewer.av1) codecs.push_back("av1");
    if (host.vp9 && viewer.vp9) codecs.push_back("vp9");
    if (host.vp8 && viewer.vp8) codecs.push_back("vp8");
    if (host.h264 && viewer.h264) codecs.push_back("h264");
  }
  // Always offer tiles: even in the pinned stream mode the toolbar keeps a
  // manual "平铺" choice. In tiles-only mode this is the sole entry.
  codecs.push_back("tiles");
  return codecs;
}

/// Codecs a viewer asked to decode that this host cannot encode at all.
///
/// The `welcome` publishes `stream_codecs` as the intersection of both sides.
/// Without this list a viewer that advertised AV1 or VP9 only sees it missing
/// from the toolbar and has to guess whether the host lacks the encoder, the
/// viewer cannot decode it, or the host pinned a different path. Names come in
/// the same preference order as `advertised_stream_codecs`.
inline std::vector<std::string> refused_stream_codecs(
    const stream_codec_capabilities& host,
    const stream_codec_capabilities& viewer) {
  std::vector<std::string> refused;
  if (viewer.av1 && !host.av1) refused.push_back("av1");
  if (viewer.vp9 && !host.vp9) refused.push_back("vp9");
  if (viewer.vp8 && !host.vp8) refused.push_back("vp8");
  if (viewer.h264 && !host.h264) refused.push_back("h264");
  return refused;
}

/// Applies the host video path to a capture source. A "stream" mode pins
/// stream_always_ unless the viewer chose tiles by hand; auto and tiles both
/// release the forced mode so the adaptive switch owns the decision.
/// `force_stream` is for the secure desktop, which cannot be captured as
/// tiles and therefore ignores a tiles preference. `codec_available` lets the
/// supervisor keep the lock off while the pinned encoder cannot be built
/// (wrong build, no VP9 backend): the UI reports that case instead of
/// pretending the stream is running.
template <typename Capture>
inline void apply_video_mode(Capture& capture, const std::string& video_mode,
                             const std::string& preference, int enter_percent,
                             bool force_stream = false,
                             bool codec_available = true,
                             int stream_fallback_override = -1) {
  capture.set_stream_always(force_stream ||
                            stream_always_for(video_mode, preference));
  capture.set_stream_locked(codec_available && stream_locked_for(preference));
  capture.set_stream_fallback(
      stream_fallback_override >= 0
          ? stream_fallback_override != 0
          : (force_stream || stream_fallback_for(video_mode, preference)));
  capture.set_stream_enter_percent(enter_percent);
}

/// Applies an explicit video path/codec choice (settings save, toolbar
/// `video-mode`/`stream-codec` message) to a capture source in one step.
///
/// Both the HTTP settings route and the session socket route call this, so a
/// choice made in one place behaves exactly like the same choice made in the
/// other. It sets the forced/locked flags, the per-codec allowed flags (an
/// explicit encoder enables just itself, "tiles" disables every stream codec),
/// and nudges the capture into the stream for any non-tiles codec. Keeping
/// the nudge and the flags together is what makes the settings page take
/// effect immediately instead of waiting for the next supervisor tick.
template <typename Capture>
inline void apply_video_choice(Capture& capture, const std::string& video_mode,
                               const std::string& codec,
                               uint64_t request_ms = 15000) {
  const std::string mode = normalize_video_mode(video_mode);
  const std::string preference = codec.empty() ? "auto" : codec;
  const bool stream_always = stream_always_for(mode, preference);
  capture.set_stream_always(stream_always);
  capture.set_stream_locked(stream_locked_for(preference));
  capture.set_stream_fallback(stream_fallback_for(mode, preference));
  if (preference != "auto") {
    capture.set_av1_stream_allowed(preference == "av1");
    capture.set_h264_stream_allowed(preference == "h264");
    capture.set_vp9_stream_allowed(preference == "vp9");
    capture.set_vp8_stream_allowed(preference == "vp8");
  } else if (mode == "tiles") {
    // The explicit tiles mode must not keep streaming until the supervisor's
    // next tick: close every encoder right away.
    capture.set_av1_stream_allowed(false);
    capture.set_h264_stream_allowed(false);
    capture.set_vp9_stream_allowed(false);
    capture.set_vp8_stream_allowed(false);
  }
  // An explicit encoder overrides the tiles video mode, so it still gets the
  // stream nudge; plain tiles never does.
  if (preference != "tiles" &&
      (mode != "tiles" || is_explicit_stream_codec(preference))) {
    capture.request_stream(request_ms);
  }
}

}  // namespace molink
