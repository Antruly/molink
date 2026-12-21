#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "capabilities.h"
#include "clipboard_pull.h"
#include "protocol/channel_set.h"
#include "stats/drop_rate.h"
#include "stats/stream_rate.h"
#include "transport/channel_scheduler.h"
#include "transport/session_transport.h"

namespace molink {

class session_controller;
class rtc_session;
class deflate_encoder;

/// Send-side tile-compression counters and pressure. Shared through a
/// shared_ptr so session snapshots (which copy the record) observe the same
/// numbers, and so the app-loop send path and the supervisor's push clock can
/// read them without a data race.
struct tile_send_state {
  /// FRAME payload bytes before the send-side compressor (raw capture payload).
  std::atomic<uint64_t> in_bytes{0};
  /// Wire FRAME bytes after the send-side compressor (plus the MOLK packet
  /// header, counted the same way as `in_bytes` so the ratio is honest).
  std::atomic<uint64_t> out_bytes{0};
  /// Tile frames handed to the transport.
  std::atomic<uint64_t> frames{0};
  /// Time spent in the send-side compressor for the newest tile frame, us.
  std::atomic<uint64_t> encode_us{0};
  /// True when the newest frame this session received was a tile frame (not a
  /// low-delay stream frame), so the push clock only throttles tiles.
  std::atomic<bool> last_tiles{false};
};

struct session_info {
  uint32_t id = 0;
  std::string public_id;      ///< e.g. "A3F-9K2-X7Q", the molink://session id
  std::string peer_ip;
  unsigned int peer_port = 0;
  bool authenticated = false;
  /// Which independent page opened this session: desktop (the default and the
  /// only one that receives video), files, chat or terminal. Normalized from
  /// hello by normalize_session_intent().
  std::string intent = "desktop";
  /// What this viewer may do. Copied from the host's access policy when the
  /// session is created, and replaced when an access request is approved with
  /// a different preset. Read through session_registry so a concurrent update
  /// from an HTTP route is visible.
  uint32_t capabilities = kCapabilityAll;
  /// The client advertised AV1 support in hello (the connect proxy injects it
  /// when its core was built with dav1d). AV1 patches are only produced when
  /// every authenticated session supports them.
  bool av1 = false;
  /// The client advertised that it can decode the low-delay AV1 stream (a
  /// stateful decoder). Stream mode is only used while every viewer can.
  bool av1_stream = false;
  /// The client advertised that it can decode a low-delay H.264 stream
  /// (WebCodecs in the browser). Used when not every viewer can decode AV1.
  bool h264_stream = false;
  bool vp9_stream = false;
  bool vp8_stream = false;
  /// The client advertised `seq_clock` in hello: it understands the per-cell
  /// applied-sequence map and can name the cells it missed.
  bool seq_clock = false;
  /// The client advertised `tile_deflate` in hello: it can inflate the
  /// per-tile zlib streams the send thread now produces. A client that does
  /// not advertise it receives the same raw/interleaved frames as before.
  bool tile_deflate = false;
  /// Send-thread tile compression counters and the zlib stream reused across
  /// frames. The encoder is touched only on the app-loop send path.
  std::shared_ptr<tile_send_state> tile_state =
      std::make_shared<tile_send_state>();
  std::shared_ptr<deflate_encoder> tile_encoder;
  /// The client advertised `clipboard_stream` in hello: it can answer a
  /// range fetch for a file on its clipboard. The host then offers virtual
  /// files (FileGroupDescriptorW + FileContents) and never stages them under
  /// ~/moLink. Without it the eager upload path stays in use.
  bool clipboard_stream = false;
  /// The client advertised `clipboard_pull` in hello: it understands
  /// `clipboard-sync.files` and answers with `clipboard-pull` range requests.
  /// Older clients only get the legacy path list, so a files-only
  /// `clipboard-sync` cannot clear their text clipboard.
  bool clipboard_pull = false;
  /// The client advertised `clipboard.ack` in hello (nested) or `clipboard_ack`
  /// (flat): it understands the `clipboard` action `applied` receipt the host
  /// sends after a local copy lands, including why a fragment was dropped. A
  /// client that stays quiet is never sent it, because an older client reads
  /// every `clipboard` message as the remote value and would clear its own.
  bool clipboard_ack = false;
  /// The client advertised `audio.opus` in hello (nested) or `audio_opus`
  /// (flat): it can decode Opus packets. The welcome then names the codec this
  /// session will actually receive, so a client that cannot decode keeps PCM.
  bool audio_opus = false;
  /// The file list last published to this session, used to validate a
  /// `clipboard-pull`. 1-based ids map to positions in this vector. Guarded by
  /// session_registry::mu_; use the registry accessors, not the field.
  std::vector<clipboard_offer_entry> clipboard_offer;
  /// The clipboard was owned by an inner RDP session when that offer was
  /// published; the viewer is told to materialise files instead of streaming
  /// virtual ones.
  bool clipboard_nested_rdp = false;
  /// The client can take a WebRTC video track and data channel (Phase 4).
  bool webrtc = false;
  /// The peer for that track, once it exists. Shared because its callbacks hop
  /// to the app loop and may outlive one snapshot.
  std::shared_ptr<rtc_session> rtc;
  /// The client advertised `video_push` in hello: it wants frames on the
  /// host's clock instead of polling `request-frame`. Pull stays the
  /// compatibility path for every client that does not ask for this. This is
  /// a capability/push preference only; it says nothing about whether the
  /// window is being watched (see foreground_hint_ms).
  bool push_enabled = false;
  /// When the viewer last sent `video-push on`, as a lease (monotonic ms).
  /// 0 = not foreground, or `video-push off` cancelled it. Expires after
  /// kClipboardForegroundTtlMs unless renewed. Only an explicit video-push
  /// message touches this; `video_push` in hello must never set it.
  uint64_t foreground_hint_ms = 0;
  /// Viewer-owned picture preset last applied for this session. Globally the
  /// capture can only encode one preset at a time (last writer wins), but the
  /// host never pushes this value back to any viewer's UI.
  std::string encoding_preset;
  /// The preset asked for 4:4:4. While any live session wants it the
  /// low-delay 4:2:0 stream stays off and the host keeps the BGRA tile path.
  bool no_subsampling = false;
  /// This viewer picked "平铺" in its own toolbar while the host stays in
  /// stream mode. Only this session is served full-screen tile refreshes; the
  /// host settings and every other viewer keep streaming.
  bool stream_tiles = false;
  /// Throttle for the per-session tile override (monotonic ms).
  uint64_t last_tile_send_ms = 0;
  /// Last time (monotonic ms) this session received a sequence map, so a
  /// polling client is not flooded while the screen is static.
  uint64_t last_seq_ms = 0;
  /// What the viewer last reported about its own pipeline (see the "viewer"
  /// control message). Freshness is tracked so a silent viewer stops counting.
  double viewer_paint_fps = 0;
  int viewer_dropped = 0;
  double viewer_rx_rate = 0;
  /// Last round-trip time the viewer measured (ms); 0 = not reported yet.
  double viewer_rtt_ms = 0;
  uint64_t viewer_stats_ms = 0;
  /// The viewer acknowledges every painted frame with `viewer-frames`. The
  /// newest acknowledged capture sequence and when it arrived (monotonic ms).
  /// A stale acknowledgement is ignored: a viewer that stopped painting must
  /// not hold the whole clock down.
  bool frame_ack = false;
  int64_t viewer_ack_seq = -1;
  uint64_t viewer_ack_ms = 0;
  /// When the first picture went to this viewer, used as the acknowledgement
  /// reference until its first ack arrives. Without it a viewer that
  /// acknowledges once a second received the whole capture backlog while that
  /// first ack was in flight -- 30 pictures in the first second of an 18 s
  /// measurement, which is the overshoot the ack window exists to prevent.
  uint64_t viewer_first_send_ms = 0;
  /// Queue probe for a viewer that does not acknowledge frames: when the
  /// outstanding `ping` went out (0 = none waiting), the stamp it carried so
  /// the echoed `pong` can be matched, when the last probe was sent, the
  /// viewer's smallest measured round trip (its base latency) and whether it
  /// has ever answered. A viewer that never answers is not held back.
  uint64_t link_probe_ms = 0;
  uint64_t link_probe_last_ms = 0;
  double link_probe_stamp = 0;
  double link_probe_base_ms = 0;
  bool link_probe_answered = false;
  /// Identity the client reported in hello; lets a shared chat label who sent
  /// each message when several viewers are connected.
  std::string client_name;
  std::string client_id;
  /// Major wire version the viewer advertised in hello; 0 when the hello
  /// predates the field or carried a value the host could not read. A newer
  /// version never reaches a live session: the hello is refused first.
  int viewer_protocol = 0;
  /// Channel set this session may use, already intersected with what the host
  /// serves. Every channel the host has when the viewer did not declare a
  /// list, so a client from before the field keeps its traffic unchanged.
  uint32_t channels = protocol::kChannelsAll;
  /// True when `channels` came from the viewer's hello rather than the legacy
  /// default; the welcome echoes both so the page can tell them apart.
  bool channels_declared = false;
  /// What the viewer asked for before the host applied its own gates (the
  /// remote-terminal switch, the video/desktop intent rule, the clipboard
  /// kill switch). Kept only to explain a held-back channel: the welcome and
  /// /api/stats report `channels_requested` next to the granted set, so a
  /// viewer that asked for `terminal` on a host with the feature off sees
  /// "refused" instead of guessing whether its hello was read.
  uint32_t channels_requested = protocol::kChannelsAll;
  /// Waiting for the local user to approve a no-code request.
  bool awaiting_approval = false;
  uint32_t access_request_id = 0;
  uint64_t connected_ms = 0;
  uint64_t last_seen_ms = 0;
  uint64_t last_ping_ms = 0;
  /// Last input message from this viewer. Used to pick the active session for
  /// clipboard routing when the viewer has no fresh foreground lease.
  uint64_t last_input_ms = 0;
  /// Input events this viewer has injected since it connected, and when the
  /// last one arrived. `last_input_ms` is also refreshed by a foreground
  /// lease, so it cannot answer "is the page still sending input"; these two
  /// let the stats panel tell a viewer that stopped sending from one that is
  /// simply watching.
  uint64_t input_events = 0;
  uint64_t last_input_event_ms = 0;
  /// Last normalized pointer position this viewer reported (0..1) and whether
  /// its primary button is down. The capture veto keeps its own copy on the
  /// capture thread (see capture_source::note_pointer); these fields exist so
  /// the `input.drag` diagnostic can say where a drag started and ended.
  double pointer_x = 0;
  double pointer_y = 0;
  bool pointer_primary_down = false;
  uint64_t frames_sent = 0;
  /// Low-delay stream frames this viewer received, the wire bytes they took
  /// (packet header included, counted the same way as the tile counters), and
  /// the codec byte of the newest one. The capture can encode two streams at
  /// once for viewers with different decoders; these per-viewer counters are
  /// how the stats panel shows which rung a viewer is actually on, and that a
  /// viewer without a stream is not being paid for by the one with it.
  /// `stream_codec` is 0 until the first stream frame.
  uint64_t stream_frames = 0;
  uint64_t stream_bytes = 0;
  uint8_t stream_codec = 0;
  /// Wire bitrate this viewer is receiving, folded from the frames actually
  /// handed to its transport. The app loop writes it and `/api/stats` reads it
  /// from a worker, so the state carries its own lock instead of leaning on the
  /// registry mutex, which the send path never takes.
  std::shared_ptr<byte_rate_state> stream_rate =
      std::make_shared<byte_rate_state>();
  /// Video frames this session's transport discarded locally instead of
  /// putting them on the wire (bounded TCP backlog, relay egress budget).
  /// Cumulative for the life of the connection: the push clock harvests the
  /// transports' own take-and-reset counter, adds it here, and the stats panel
  /// reads this field so a slow viewer stays attributable after the fact.
  uint64_t egress_drops = 0;
  /// The last ten seconds of `egress_drops` readings, taken by the supervisor
  /// once a second rather than by whoever has the stats panel open. That way
  /// the trend survives a closed panel: reopening it shows the rate a viewer
  /// is currently losing frames at, not a curve that restarts at zero.
  /// Guarded by session_registry::mu_.
  std::vector<drop_sample> drop_history;
  /// Audio packets this session put on the wire and their wire bytes (header
  /// included, the same way the video pipeline counts). Both stay 0 until the
  /// viewer subscribes, which is how the stats panel tells "audio negotiated
  /// but nothing carried" from "audio is flowing".
  uint64_t audio_packets = 0;
  uint64_t audio_bytes = 0;
  /// The same wire bytes folded into a closed rate window, so the panel can
  /// show what the audio channel carries *now*. The loopback gates silence
  /// (no packets while the host is quiet), so a lifetime byte total cannot
  /// tell "silent right now" from "this viewer never subscribed"; a current
  /// rate of zero says the channel is open but quiet.
  std::shared_ptr<byte_rate_state> audio_rate =
      std::make_shared<byte_rate_state>();
  /// Milliseconds from connection to the first frame this session accepted on
  /// the wire. 0 until that frame is sent, so the stats panel can show the
  /// quality target ("first frame <= 800 ms") instead of inferring it.
  uint64_t first_frame_latency_ms = 0;
  /// Sequence on the wire (one per frame sent to this session).
  uint32_t out_seq = 0;
  /// Capture sequence this session has been brought up to. -1 means it has no
  /// usable base image yet.
  int64_t last_capture_seq = -1;
  /// Capture sequences put on the wire and not yet acknowledged (issue #509),
  /// oldest first; `unpainted_sent_frames` is its size for readers that only
  /// need the count. Empty for a viewer that never acknowledged.
  std::deque<int64_t> unacked_sent;
  int unpainted_sent_frames = 0;
  /// Interval between the viewer's frame acknowledgements (ms), folded over
  /// the last few so one late paint does not move the send window. 0 until two
  /// acknowledgements have arrived; `viewer_ack_window()` turns it into the
  /// number of pictures this viewer may hold unpainted (issue #512).
  uint64_t viewer_ack_interval_ms = 0;
  bool has_image = false;
  /// stream_epoch_id of the last mode the viewer was told about (0xffffffff
  /// forces the first frame to carry it). The client drops the previous
  /// mode's references when this changes.
  uint32_t stream_epoch = 0xffffffffu;
  /// Last time this session asked the capture for a keyframe. A viewer that
  /// can never get a picture asks on every push tick; one request a second is
  /// enough to recover and stops it from turning each tick into a full-screen
  /// encode that also advances every cell of the tile clock.
  uint64_t last_keyframe_request_ms = 0;
  /// Epoch microseconds when the capture was last asked for a keyframe. Used
  /// to accept only a keyframe produced after the request, so a skipped
  /// stream never restarts from an obsolete history keyframe.
  uint64_t keyframe_requested_us = 0;
  /// True once this session's own `request-keyframe` reached the capture. The
  /// viewer's first request must not be swallowed by the rate limit above: an
  /// internal recovery path may have set it moments before (a session start,
  /// a replayed delta, a refused frame), and dropping that first explicit
  /// request left a viewer rejecting every delta for a full second.
  bool keyframe_request_seen = false;
  /// Rate limit for the recovery actions taken when the video queue drops a
  /// frame (one keyframe request and one `stream-gap` notice per interval).
  video_drop_throttle video_drop;
  /// Cursor state last sent to this session. 0xffffffff forces a shape send.
  uint32_t cursor_serial = 0xffffffffu;
  int cursor_x = INT32_MIN;
  int cursor_y = INT32_MIN;
  bool cursor_visible = false;
  bool cursor_has_shape = false;
  /// Transport-independent channel. Deliberately **weak**: the controller
  /// owns the transport for as long as the session is live (`transport_`), so
  /// a record that outlives teardown (a snapshot held by a worker, a posted
  /// push lambda) cannot keep a closed connection alive or dereference one.
  /// Every send path locks this first and skips the work when it is expired.
  std::weak_ptr<session_transport> transport;
  /// Last `video.drop reason=no_transport` line (monotonic ms), so a push clock
  /// that keeps winning the race against teardown does not flood the log.
  uint64_t last_no_transport_log_ms = 0;
  /// Keeps the session state machine alive while the transport handlers are
  /// installed. Set by session_controller::start().
  std::shared_ptr<session_controller> controller;
};

/// Tracks every live WebSocket session. The registry owns the records, not the
/// connections: libuvcpp owns those and recycles them on close. Callers hold a
/// shared_ptr so a record cannot disappear between a lookup and a send.
class session_registry {
 public:
  /// Refused because a connection limit was reached. The controller logs
  /// `session.reject reason=limit` and closes the transport.
  enum class add_status {
    ok,
    global_unauthenticated_limit,
    per_ip_unauthenticated_limit,
  };

  /// Unauthenticated connections are cheap but must not be free: 64 may wait
  /// for a hello in total, and 16 per peer address. Authenticated sessions
  /// have their own budget.
  static constexpr std::size_t kMaxUnauthenticated = 64;
  static constexpr std::size_t kMaxUnauthenticatedPerIp = 16;
  static constexpr std::size_t kMaxAuthenticated = 32;

  std::shared_ptr<session_info> add(
      std::shared_ptr<session_transport> transport,
      add_status* status = nullptr);
  void remove(uint32_t id);
  std::shared_ptr<session_info> find(uint32_t id);
  std::shared_ptr<session_info> find_by_public_id(const std::string& public_id);
  std::vector<session_info> snapshot() const;
  std::size_t size() const;
  bool has_authenticated() const;
  /// Authentication is written by the session thread and read by the
  /// supervisor thread through snapshot(); take the registry lock so the
  /// flag is actually visible before the 5 s hello timeout is evaluated.
  /// Returns false when the authenticated-session budget is already full.
  bool set_authenticated(const std::shared_ptr<session_info>& s);
  void set_awaiting_approval(const std::shared_ptr<session_info>& s,
                             bool awaiting);
  /// Replaces the capability mask of a live session (per-session override).
  bool set_capabilities(uint32_t id, uint32_t capabilities);
  /// Lock-protected read of one capability bit.
  bool has_capability(uint32_t id, capability value) const;
  uint32_t capabilities(uint32_t id) const;
  void touch(session_info& s);
  /// Adds frames one session's transport refused to queue. Called with the
  /// count the transport's take-and-reset counter returned, so the lifetime
  /// total survives the push clock's periodic harvest.
  void note_egress_drops(uint32_t id, uint64_t frames);
  /// Appends one `egress_drops` reading per authenticated session and prunes
  /// readings older than the rate window. Called from the supervisor's
  /// one-second clock, so the history exists whether or not anyone has the
  /// stats panel open.
  void sample_drop_rates(uint64_t now_ms);
  /// Frames one session lost per minute over the readings still inside the
  /// window. Nothing when the supervisor has not sampled it twice yet, when
  /// the counter went backwards, or when the newest reading is stale.
  std::optional<uint32_t> drop_rate_per_min(uint32_t id,
                                            uint64_t now_ms) const;
  /// Bits per second this session is receiving over the last closed rate
  /// window. Nothing before the first window closes or when the session is
  /// gone; 0 once the stream has stopped long enough to be stale.
  std::optional<uint32_t> stream_kbps(uint32_t id, uint64_t now_ms) const;
  /// Bits per second this session's audio channel put on the wire over the
  /// last closed window. Nothing before one closes or when the session is
  /// gone; 0 while the loopback is gated on silence or has gone stale.
  std::optional<uint32_t> audio_kbps(uint32_t id, uint64_t now_ms) const;
  /// Records the file list just published to one session. A later pull is
  /// validated against it.
  void set_clipboard_offer(uint32_t id,
                           std::vector<clipboard_offer_entry> files,
                           bool nested_rdp);
  /// Copy of that list (empty when the session is gone or the host has not
  /// published files yet).
  std::vector<clipboard_offer_entry> clipboard_offer(uint32_t id) const;

 private:
  mutable std::mutex mu_;
  std::vector<std::shared_ptr<session_info>> sessions_;
  uint32_t next_id_ = 1;
};

}  // namespace molink
