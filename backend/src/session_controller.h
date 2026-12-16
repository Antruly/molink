#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>

#include <webapp/uvcpp_web_json.h>

#include "access_requests.h"
#include "audio/audio.h"
#include "audio/voice.h"
#include "auth_state.h"
#include "call_hub.h"
#include "capture/capture.h"
#include "capture/stream_qos.h"
#include "chat_hub.h"
#include "clipboard/clipboard.h"
#include "clipboard_lazy.h"
#include "file_transfer.h"
#include "input/display_rect.h"
#include "input/input.h"
#include "input/input_event.h"
#include "lock_state.h"
#include "network_settings.h"
#include "p2p/pending_pace.h"
#include "port_forward.h"
#include "session_registry.h"
#include "transport/session_transport.h"

namespace uvcpp {
class uvcpp_web_app;
class uvcpp_loop;
class uvcpp_timer;
}

namespace molink {

namespace notify {
class session_event_queue;
}

class terminal_service;

struct session_options {
  std::shared_ptr<auth_state> auth;
  std::string version = "0.0.0";
  int heartbeat_ms = 15000;
  int hello_timeout_ms = 5000;
  // Background browser tabs throttle timers to about once a minute, so a
  // 45 s idle close dropped otherwise healthy sessions. Five minutes leaves
  // room for a throttled ping while still reaping abandoned tabs.
  int idle_close_ms = 300000;
  std::shared_ptr<capture_source> capture;
  /// Current host-wide capture target, shared by the control handler and the
  /// supervisor. A manual switch is announced by the handler that performed
  /// it and recorded here, so the supervisor's next poll sees no change and
  /// does not send the same event again.
  std::shared_ptr<std::atomic<int>> display_index;
  std::shared_ptr<input_injector> input;
  std::shared_ptr<clipboard_service> clipboard;
  /// Host-global delayed-render registry shared by every session and by the
  /// clipboard backend. Null when the build has no clipboard.
  std::shared_ptr<lazy_clipboard> lazy;
  std::shared_ptr<lock_state> lock;
  std::shared_ptr<access_request_registry> access_requests;
  /// Optional outbox for Telegram session events (M4). Filled on the session
  /// thread and drained by the notifier; publishing never blocks and is
  /// bounded, so an outage on the Bot API side cannot touch the session path.
  std::shared_ptr<notify::session_event_queue> events;
  std::shared_ptr<network_settings> network;
  std::shared_ptr<chat_hub> chat;
  std::shared_ptr<audio_hub> audio;
  /// Host-global remote terminals. The same service backs `/ws/terminal` and
  /// the `terminal` channel on this connection, so a terminal opened from one
  /// path can be re-attached from the other.
  std::shared_ptr<terminal_service> terminal;
  /// Live remote-terminal switch (`terminal_enabled`). Null when the build
  /// serves no terminal at all; the hello path masks the channel out then.
  std::function<bool()> terminal_enabled;
  std::shared_ptr<call_hub> call;
  std::shared_ptr<voice_engine> voice;
  std::shared_ptr<std::atomic<int>> bound_port;
  bool http2_available = false;
  /// The QUIC session listener is up and reachable on network->quic_port.
  /// Shared because the listener starts on the app loop *after* the handlers
  /// are registered; the welcome reads the live value.
  std::shared_ptr<std::atomic<bool>> quic_available;
  /// The TCP data listener (`tcp_data_port`) is up.
  std::shared_ptr<std::atomic<bool>> tcp_available;
  /// The HTTP/3 WebSocket listener (`http3_port`) is up.
  std::shared_ptr<std::atomic<bool>> http3_available;
  int tile_size = 0;
  /// Host-wide switch (`--no-compress`): the send thread may not deflate tile
  /// frames either. The active quality preset's own `compress` flag is checked
  /// separately through the capture source.
  bool tile_compress_allowed = true;
  std::string device_id;
  std::string device_name;
  /// Why capture is not the native backend, in the host's own words
  /// (`--no-capture`, a missing screen-recording grant, a portal refusal).
  /// The startup summary and `/healthz` already carry it; the welcome repeats
  /// it so a viewer whose first frame never arrives can name the reason
  /// instead of guessing between "locked", "not allowed" and "busy".
  std::string capture_note;
  /// Why this host has no loopback audio, in the host's own words (no sound
  /// server, no default output, platform without loopback capture). Same
  /// string `/healthz` reports as `services.audio_note`; the welcome only
  /// carries it when audio is off, so a viewer can name the reason instead
  /// of hiding the audio control without explanation.
  std::string audio_note;
  /// Host certificate fingerprint advertised to clients for pinning.
  std::string cert_fingerprint;
  /// SHA-256 of the short-lived WebTransport certificate, when that endpoint
  /// is up. A browser pins it through `serverCertificateHashes`.
  std::string webtransport_fingerprint;
  /// The WebTransport listener is up on network->webtransport_port.
  std::shared_ptr<std::atomic<bool>> webtransport_available;
  /// The host web listener itself speaks TLS (direct LAN encryption).
  bool tls_enabled = false;
  /// Hop a callback onto the app loop (used for clipboard results, which are
  /// produced on the clipboard thread).
  std::function<void(std::function<void()>)> post;
  /// Shared with p2p_manager: a session ending opens a short window during
  /// which the host polls the directory for pending connects at a quarter of
  /// the idle interval, because that is when a viewer reconnects. Null in
  /// builds without signalling; the poller then keeps the idle pace.
  std::shared_ptr<pending_pace> poll_pace;
  /// Live `port_forward_enabled` switch. The target side reads it for every
  /// `forward-open`; empty means disabled.
  std::function<bool()> port_forward_enabled;
  uvcpp::uvcpp_loop* loop = nullptr;
};

/// Transport-independent session state machine: hello, frame pulls, input,
/// clipboard, cursor and the adaptive capture-rate message. A WebSocket
/// adapter feeds it text/binary messages; a future TCP/QUIC adapter can reuse
/// it by implementing session_transport and calling start().
class session_controller final
    : public std::enable_shared_from_this<session_controller> {
 public:
  session_controller(std::shared_ptr<session_registry> registry,
                     std::shared_ptr<session_transport> transport,
                     session_options options);
  ~session_controller();

  /// Registers the session and installs transport handlers. Returns false when
  /// the peer is blocked/banned or its initial token is rejected (the
  /// transport is closed in that case).
  bool start(const std::string* initial_token);

  /// Host-initiated disconnect (the local sessions API). Closes the transport
  /// with the policy code and a reason the viewer and the Telegram `closed`
  /// event both see. Runs on the app loop, like the HTTP handler that calls
  /// it; a session that has already finished is left alone.
  void kick();

 private:
  void on_text(const std::string& text);
  void on_binary(const uint8_t* data, std::size_t len);
  void on_close(int code, const std::string& reason);
  /// Closes the transport from this side. Stops the push clock, drops the
  /// registry's weak view, then closes libuvcpp (a locally initiated close
  /// never reports back through on_close), and finally tears the session down.
  void close_transport(int code, const std::string& reason);
  /// Idempotent session teardown shared by peer close and local close.
  void finish_close(int code, const std::string& reason);
  void send_welcome_message();
  /// Creates the reconnect credential handed out in the welcome. A client
  /// that drops and reconnects presents it instead of spending another use of
  /// a multi-use verification code.
  void issue_resume_token();
  /// Sends the chat history and starts receiving new messages. Called once the
  /// session has authenticated.
  void attach_chat();
  void chat_history();
  void attach_call();
  /// Registers this connection's terminal identity and output listener. Done
  /// at start so output produced before `term-attach` is still buffered by the
  /// host-global ring rather than dropped by a missing subscriber.
  void start_terminal_channel();
  /// Removes the listener and reclaims the terminals this connection opened.
  /// Terminals another viewer opened are only detached and keep running.
  void stop_terminal_channel();
  /// True when a terminal can be opened on this connection right now.
  bool terminal_channel_open() const;
  /// `term-open` / `term-attach` / `term-resize` / `term-close` on this
  /// socket. Same request and reply shapes as `/ws/terminal`, so the viewer
  /// uses one parser for both paths.
  void on_terminal_text(const std::string& type,
                        const uvcpp::uvcpp_json& j);
  /// Sends one output chunk as a `terminal_data` packet on the control
  /// channel. Chunks are already bounded by the terminal service's poll.
  void send_terminal_output(uint64_t id, uint64_t seq, const uint8_t* data,
                            std::size_t len);
  void send_terminal_json(const uvcpp::uvcpp_json& j);
  /// Re-aligns the injector with the capture when the host changes resolution
  /// or display layout. Called before each input message, so the click that
  /// follows a resolution change already uses the new rectangle.
  void sync_input_rect();
  /// Releases modifiers this session never sent a key-up for. The scan runs
  /// every 10 s; the lease is 360 s.
  void expire_held_keys();
  void start_held_key_scan();
  /// Hop the call event onto the app loop: accept/decline arrive on an HTTP
  /// worker thread, while the voice engine and the websocket are owned by the
  /// app loop. Running both sides on the same thread also keeps the WASAPI
  /// COM objects in one apartment.
  void on_call_event(const call_snapshot& snapshot, const std::string& event);
  void apply_call_event(const call_snapshot& snapshot,
                        const std::string& event);
  void start_voice();
  void stop_voice();
  void send_voice(std::vector<uint8_t> pcm);
  void update_file_retry_timer();
  /// Host-side delayed clipboard rendering: ask this session's viewer for one
  /// offered file. Runs on the app loop (posted by the clipboard thread).
  void request_lazy_file(std::size_t index);
  /// Streaming offer: ask the viewer for one byte range of one file. The
  /// waiting thread is an IStream::Read (Explorer's paste), never this loop.
  void request_lazy_range(std::size_t index, uint32_t id, uint64_t offset,
                          uint32_t length);
  void on_upload_event(int tag, file_transfer::upload_event event,
                       uint32_t id, uint64_t received, uint64_t size,
                       const std::string& path);
  void send_lazy_offer_reply(bool ok, bool stream,
                             const std::string& message,
                             bool compat = false);
  /// Push the host's current clipboard (text and virtual files) to this
  /// session. Called after authentication and when the viewer switches to
  /// this tab; `reason` is "connect" or "switch" and goes into the log.
  void announce_current_clipboard(const char* reason);
  void send_json_string(const std::string& text);
  bool send_file_chunk(uint32_t id, uint64_t offset, const uint8_t* data,
                       std::size_t len);
  /// Answer a `clipboard-pull` with a `clipboard_file` (0x18) packet:
  /// u32 file id, u32 status, u64 offset, then the requested bytes.
  void send_clipboard_file_reply(uint32_t id, uint32_t status, uint64_t offset,
                                 const uint8_t* data, std::size_t len);
  /// @p resume marks the first audible packet after a muted stretch or a
  /// format change: the viewer resets its jitter buffer and adopts the
  /// rate/channels carried by the control marker.
  /// PCM listeners get the hub's shared buffer; Opus listeners get one packet
  /// per 20 ms frame. Both end up in the same audio channel, tagged with the
  /// codec the welcome promised.
  void send_audio(audio_pcm_ptr pcm, bool resume);
  void send_audio_opus(audio_opus_packet packet, bool resume);
  void send_audio_payload(const uint8_t* bytes, std::size_t size,
                          const char* codec, bool resume);
  /// Brings up the WebRTC peer for a session that asked for one (Phase 4).
  void start_rtc(const std::shared_ptr<session_info>& session);
  /// Called from the local approval dialog (through the request registry).
  /// @p policy is the preset the local user chose, or empty for the host
  /// default.
  void approve_access_request(const std::string& policy);
  void deny_access_request();

  std::shared_ptr<session_registry> registry_;
  /// Owning reference to the transport for this controller's whole life. The
  /// registry record only carries a weak view, which close_transport() drops
  /// before the connection can be recycled; the owner is deliberately not
  /// reset there because clipboard/audio callbacks may copy it from other
  /// threads. The transport itself is latched closed by its close().
  std::shared_ptr<session_transport> transport_;
  std::weak_ptr<session_info> session_;
  /// Set by finish_close(); a local close and a late peer-close callback must
  /// not run the teardown twice.
  bool finished_ = false;
  session_options options_;
  /// Issued once per connection; unknown to the host after a restart, in
  /// which case the client falls back to its verification code.
  std::string resume_token_;
  std::unique_ptr<file_transfer> files_;
  /// Target side of TCP port forwarding for this session. Null until start();
  /// stop() closes every target connection when the session goes away.
  std::unique_ptr<port_forward_host> forward_host_;
  /// The source behind this session's current lazy offer. Uploads are tagged
  /// with a range owned by one offer, so a stale upload cannot complete a
  /// newer offer's file.
  std::shared_ptr<lazy_blob_source> lazy_source_;
  /// Set when the current offer is a streaming one; the `clipboard_range`
  /// binary packet is routed here.
  std::shared_ptr<remote_file_source> stream_source_;
  int lazy_tag_base_ = 0;
  static constexpr int kLazyTagStride = 64;
  std::unique_ptr<uvcpp::uvcpp_timer> file_retry_timer_;
  int chat_subscription_ = 0;
  int audio_subscription_ = 0;
  int call_subscription_ = 0;
  /// Terminal identity and listener for this connection; 0 when the build
  /// serves no terminal. `terminal_attached_` is the set this viewer may send
  /// input to and receive output for.
  uint64_t terminal_viewer_ = 0;
  uint64_t terminal_listener_ = 0;
  std::set<uint64_t> terminal_attached_;
  bool voice_active_ = false;
  bool announced_initial_files_ = false;
  /// Rate limit for reporting silent input-injection failures to the client.
  std::uint64_t last_input_error_ms_ = 0;
  /// Keys this session pressed and has not released. `release_all` at close
  /// touches only these, so another viewer's held modifier survives.
  held_key_state held_keys_;
  /// Fractional wheel notches that did not reach a whole notch yet.
  wheel_accumulator wheel_notches_;
  /// Rectangle last given to the injector.
  display_rect_state input_rect_;
  std::unique_ptr<uvcpp::uvcpp_timer> held_scan_timer_;
  static constexpr std::uint64_t kHeldKeyTimeoutMs = 360000;
  static constexpr std::uint64_t kHeldKeyScanMs = 10000;
};

/// Sends keepalive pings and reaps sessions that never authenticated or went
/// silent. Runs its own thread and posts back to the app loop, because libuv
/// handles are loop-affine.
class session_supervisor {
 public:
  session_supervisor(uvcpp::uvcpp_web_app& app,
                     std::shared_ptr<session_registry> registry,
                     session_options options);
  ~session_supervisor();

  session_supervisor(const session_supervisor&) = delete;
  session_supervisor& operator=(const session_supervisor&) = delete;

  void start();
  void stop();

 private:
  void run();
  /// Fixed frame clock for sessions that asked the host to push video.
  void run_push_clock();
  /// True when some authenticated session is a desktop viewer that negotiated
  /// the video channel; that alone keeps the capture thread awake. The codec
  /// plan is deliberately not part of this answer: a viewer that pulls frames
  /// has not necessarily declared a decoder yet, and its hello has to be enough.
  bool desktop_viewer_attached() const;

  uvcpp::uvcpp_web_app& app_;
  std::shared_ptr<session_registry> registry_;
  session_options options_;
  std::thread thread_;
  std::thread push_thread_;
  std::atomic<bool> running_{false};
  /// Last AV1 policy value announced to the capture source (diagnostics).
  bool av1_allowed_ = false;
  /// Weight-based stream controller: stretches or squeezes the user's
  /// anchors from the viewers' paint rate, drops and RTT.
  stream_qos qos_;
  /// A viewer joined: the picture starts on the stream instead of tiles so the
  /// first seconds do not pay the full-screen tile keyframe.
  bool had_viewers_ = false;
  static constexpr uint64_t kJoinStreamMs = 10000;
  /// Tiles send changed pixels every frame; above this the link and the
  /// viewer's decompressor are the limit, not the codec.
  static constexpr int kTileMaxFps = 30;
  /// Capture-stats reporting: previous sample, to derive the achieved rate.
  std::chrono::steady_clock::time_point last_capture_at_{};
  /// audio.stats window; the requirement is one line every five seconds.
  std::chrono::steady_clock::time_point last_audio_stats_at_{};
  uint64_t last_capture_frames_ = 0;
  /// Consecutive one-second samples with a viewer behind; two are needed
  /// before the capture is told to cut detail, so one hiccup cannot soften
  /// the picture.
  int viewer_behind_streak_ = 0;
  /// Last `video.drop` line; a sustained egress backlog writes at most one
  /// per two seconds instead of one per discarded frame.
  uint64_t last_video_drop_log_ms_ = 0;
  /// Last `video.ack` line: same throttle, for the frame-acknowledgement cap.
  uint64_t last_video_ack_log_ms_ = 0;
  /// Clock-tick tally: while a due tick sends nothing, one `video.push` line
  /// every two seconds names where the picture stopped (window holds, a
  /// keyframe wait, or a send that found nothing new) -- without a probe.
  uint64_t push_tally_ms_ = 0;
  uint64_t push_tally_due_ = 0;
  uint64_t push_tally_posted_ = 0;
  uint64_t push_tally_ran_ = 0;
  uint64_t push_tally_sent_ = 0;
  /// CPU AV1 speed sample for the screen it was taken on. Consulted only when
  /// the host has no hardware AV1 encoder.
  av1_speed_sample av1_speed_;
  std::string av1_speed_key_;
  uint64_t av1_speed_at_ms_ = 0;
  /// Whether this CPU-only host measured AV1 fast enough for the auto rung.
  /// Measures once per screen size; a rejected sample is retried after a few
  /// minutes so a busy session start does not keep AV1 off forever.
  bool av1_cpu_fast();
};

}  // namespace molink
