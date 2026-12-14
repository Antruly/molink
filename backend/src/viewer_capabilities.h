#pragma once

#include <initializer_list>

#include <webapp/uvcpp_web_json.h>

namespace molink {

/// What one viewer said it can decode or drive, read from its `hello`.
///
/// Newer clients pack these into one object:
///
///   "capabilities": {
///     "video":     {"h264":true, "vp9":true, "vp8":false, "av1":true,
///                   "av1_stream":false, "webrtc":true, "seq_clock":true,
///                   "tile_deflate":true, "video_push":true},
///     "clipboard": {"stream":true, "pull":true}
///   }
///
/// Clients from before 0.12.67 send the same facts as flat booleans
/// (`h264_stream`, `tile_deflate`, `clipboard_stream`, ...). Each nested field
/// wins over its flat spelling when it is present and boolean; otherwise the
/// flat field answers. Only the names below are read, so a newer client may
/// add fields without this host misreading them.
struct viewer_capabilities {
  bool seq_clock = false;
  bool tile_deflate = false;
  /// The viewer wants frames on the host's clock instead of polling.
  bool video_push = false;
  bool h264 = false;
  bool vp9 = false;
  bool vp8 = false;
  bool av1 = false;
  /// Stateful low-delay AV1 decoder; `av1_native` is the pre-0.12.6x name the
  /// local core proxy still emits.
  bool av1_stream = false;
  bool webrtc = false;
  /// The viewer acknowledges painted frames with `viewer-frames`, so the host
  /// can hold the push clock to the frames it is actually painting.
  bool frame_ack = false;
  bool clipboard_stream = false;
  bool clipboard_pull = false;
  /// The viewer decodes Opus audio (`AudioDecoder`/libopus). A viewer that
  /// stays quiet gets the PCM stream it has always received.
  bool audio_opus = false;
  /// The viewer understands the `clipboard` action `applied` receipt: after a
  /// `clipboard-sync` lands on this host's clipboard it is told which flavours
  /// arrived and, when one was dropped, why. A viewer that stays quiet gets no
  /// receipt at all — an older client reads every `clipboard` message as the
  /// remote value, so an unexpected action would overwrite its own clipboard
  /// with nothing.
  bool clipboard_ack = false;
  /// True when the hello carried a usable `capabilities` object, so the log
  /// can tell which shape the viewer used.
  bool nested_object = false;
};

/// Reads the capabilities a viewer advertised in `hello`.
viewer_capabilities read_viewer_capabilities(const uvcpp::uvcpp_json& hello);

/// The flat shape this host applies, for the welcome echo and the diag log.
uvcpp::uvcpp_json viewer_capabilities_json(const viewer_capabilities& caps);

}  // namespace molink
