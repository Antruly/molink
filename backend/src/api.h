#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "access_requests.h"
#include "audio/audio.h"
#include "call_hub.h"
#include "server_client.h"
#include "capture/capture.h"
#include "chat_hub.h"
#include "clipboard/clipboard.h"
#include "auth_state.h"
#include "config.h"
#include "input/input.h"
#include "lock_state.h"
#include "network_settings.h"
#include "notify/telegram.h"
#include "port_forward.h"
#include "session_registry.h"
#include "update_service.h"

namespace uvcpp {
class uvcpp_web_app;
}

namespace molink {

class discovery_service;
class terminal_service;
class ui_store;

struct api_deps {
  std::shared_ptr<session_registry> registry;
  std::shared_ptr<capture_source> capture;
  std::shared_ptr<input_injector> input;
  std::shared_ptr<clipboard_service> clipboard;
  /// Why capture ended up where it did, in the words the startup summary and
  /// the ready line already use ("capture disabled by configuration", "screen
  /// recording permission is not granted", the portal error a Wayland host
  /// fell back from). /healthz reports it only when non-empty, so a monitor
  /// can tell a synthetic host apart from a working one without parsing logs.
  std::string capture_note;
  /// Why audio is in the state it is in, in the same words the startup summary
  /// and the ready line use: the device format when a backend started, or the
  /// reason it is off ("PulseAudio ...", "audio capture is not implemented on
  /// this platform"). /healthz reports it only when non-empty, so a monitor can
  /// tell a configured host without sound from a build that cannot capture it.
  std::string audio_note;
  /// True when the host was started with clipboard sync switched off. Lets
  /// /healthz say "disabled" instead of "none", which is what a monitor needs
  /// to tell an operator decision from a backend that failed to start.
  bool clipboard_disabled = false;
  /// Why the clipboard is in the state it is in, in the same words the startup
  /// stderr prints: the reason the backend never came up ("no clipboard sync
  /// on this Wayland session ...", the Xlib error) or that sync was switched
  /// off on the command line. Empty when a backend started; the endpoints then
  /// fall back to what that backend reaches in this session type. /healthz,
  /// /api/state, /api/info and /api/stats all report this one string, so a
  /// monitor never has to scrape the host's stderr for the reason.
  std::string clipboard_note;
  /// Why input is absent or cannot reach the desktop, in the same words
  /// /healthz reports as services.input_note: the --no-input switch, the
  /// factory error, or the backend's own reach note (a macOS host without the
  /// Accessibility grant). /healthz, /api/state, /api/device, /api/info and
  /// /api/stats all report this one string, so "none" and the reason for it
  /// never come from different places.
  std::string input_note;
  std::shared_ptr<lock_state> lock;
  std::shared_ptr<network_settings> network;
  /// This machine's persisted identity, used only while the directory has not
  /// assigned one. Prefer public_device_id() together with
  /// deps.server->status(): that is the single place the UI, /api/device and
  /// the logs take the ID from.
  std::string device_id;
  /// SHA-256 fingerprint of the host's self-signed transport certificate.
  std::string cert_fingerprint;
  /// PEM of that certificate, advertised so peers can pin the data channel.
  std::string tls_cert_pem;
  /// Random token handed only to the desktop shell through the ready line. It
  /// gates loopback web UI access when allow_web_client is off.
  std::string client_token;
  std::shared_ptr<auth_state> auth;
  std::shared_ptr<access_request_registry> access_requests;
  std::shared_ptr<chat_hub> chat;
  /// Host loopback audio, so the settings route can apply a quality change
  /// without waiting for a core restart.
  std::shared_ptr<audio_hub> audio;
  /// Host terminal sessions, so turning `terminal_enabled` off closes the
  /// live PTYs instead of leaving shells open behind the switch.
  std::shared_ptr<terminal_service> terminal;
  std::shared_ptr<call_hub> call;
  std::shared_ptr<server_client> server;
  std::shared_ptr<discovery_service> discovery;
  std::shared_ptr<ui_store> ui;
  /// Self-updater. Null when this build has updates disabled (the API then
  /// answers 503 instead of pretending to check).
  std::shared_ptr<update_service> updater;
  /// Access-request alerts. Null when the environment never configured a bot
  /// token and chat, which the stats panel reports as disabled rather than
  /// leaving out the field and looking like an old core.
  std::shared_ptr<notify::telegram_notifier> telegram;
  /// Controller-side TCP mappings owned by this core. Null when this build
  /// has no forwarding support.
  std::shared_ptr<port_forward_manager> port_forward;
  std::shared_ptr<std::atomic<int>> bound_port;
  /// True when the web port is served over TLS. /api/device reports it so a
  /// shell adopting a core it did not spawn can build the right UI URL.
  bool tls_enabled = false;
  /// True when this build can carry HTTP/2 (h2c) on the web port.
  bool http2_available = false;
  /// Set once the QUIC session listener is actually accepting.
  std::shared_ptr<std::atomic<bool>> quic_available;
  /// Set once the plain-TCP session listener is accepting.
  std::shared_ptr<std::atomic<bool>> tcp_available;
  /// Set once the HTTP/3 WebSocket listener is accepting.
  std::shared_ptr<std::atomic<bool>> http3_available;
  /// Called on the app loop after the remote-access switch changes, so the
  /// QUIC listener can move between loopback and the configured bind address.
  std::function<void(bool allow_remote)> on_access_changed;
  /// Resolved capture tile edge (0 when capture is unavailable).
  int tile_size = 0;
  int change_threshold = 0;
  core_config config;
  uint64_t started_ms = 0;
  /// Host desktop session ("x11", "wayland" or "unknown"). Linux capture and
  /// input are X11 only, so a Wayland host only reaches XWayland clients.
  std::string session_type = "unknown";
  /// True when a built frontend is mounted at "/", so the JSON index route is
  /// not registered and the static handler owns that path.
  bool serve_web = false;
};

/// Registers CORS, the bearer-token guard for /api/*, and the JSON endpoints.
/// All routes must be registered before app.start().
void register_http_routes(uvcpp::uvcpp_web_app& app, const api_deps& deps);

}  // namespace molink
