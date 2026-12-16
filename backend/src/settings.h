#pragma once

#include <string>

namespace molink {

/// The compiled-in default for app_settings::host_only.
///
/// The host-only product (被控端专用, moLink Host) is built with
/// -DMOLINK_HOST_ONLY_BUILD=ON, which makes this true. Every other build --
/// including the full product's default build -- keeps false, so their
/// behaviour is unchanged.
///
/// This is a default, not a compile-time lock: the settings file and
/// POST /api/settings can still turn host_only off. Keeping it in a single
/// constexpr function lets the settings test assert the source of the default
/// under both build configurations without duplicating the #ifdef.
constexpr bool default_host_only() {
#if defined(MOLINK_HOST_ONLY_BUILD) && MOLINK_HOST_ONLY_BUILD
  return true;
#else
  return false;
#endif
}

/// User-visible security and identity settings. Secrets live in this file
/// (0600) until the SQLite/OS-keychain migration; it is never served to a
/// remote authenticated peer.
struct app_settings {
  /// Bind the wildcard address and accept non-loopback peers. Off by default.
  bool allow_remote_access = false;
  /// This machine may only be controlled. Outbound sessions this core opens
  /// on behalf of a local page or shell are refused unless they target
  /// loopback (the "view this screen" path). Off by default; a host-only
  /// build compiles the default on (see default_host_only()).
  bool host_only = default_host_only();
  /// Allow a normal browser (not the desktop shell) to load the web UI.
  bool allow_web_client = false;
  /// Multicast LAN discovery. Requires allow_remote_access.
  bool discovery_enabled = false;
  /// Let a remote peer ask the local user for access when it has no code.
  /// The local user still has to approve every request.
  bool allow_access_requests = true;
  /// What an authenticated viewer may do by default: "full", "view_only"
  /// (screen and host audio) or "assist" (screen plus keyboard/mouse).
  /// A per-session approval can override it.
  std::string access_policy = "full";
  /// Fan a host clipboard change out to every connected viewer when no
  /// viewer is clearly the active one. Off by default: a silent fan-out let
  /// one session's clipboard overwrite another's. The explicit opt-in exists
  /// for the "one host, several screens" setup.
  bool allow_sync_between_sessions = false;
  /// Encrypt sessions that arrive through the directory/ID server. On by
  /// default; the relay already uses WSS and the cores add an end-to-end layer.
  bool encrypt_remote = true;
  /// Encrypt direct LAN sessions. Off by default so a LAN connection does not
  /// pop a self-signed certificate prompt unless the host opts in.
  bool encrypt_lan = false;
  /// User preference for the optional Windows service. Persisted so a manual
  /// stop survives restarts; an overwrite install must not force it on.
  bool service_desired_running = true;
  /// Local diagnostic log recording. On by default; switching it off keeps
  /// the in-memory ring buffer, stops writing files and does not delete the
  /// files that already exist.
  bool diag_logs_enabled = true;
  /// Allow this host to be the target of TCP port forwards. Off by default:
  /// a viewer that knows the verification code still cannot make this core
  /// open arbitrary outbound TCP connections. The controller-side mappings
  /// live in the same settings file (`port_mapping=` lines) and are refused
  /// while this is false.
  bool port_forward_enabled = false;
  /// Restrict incoming uploads and `mkdir` to explicit roots. Off by default:
  /// "write any folder the host user can write" is an existing feature, not a
  /// defect, so the sandbox is an opt-in hardening switch.
  bool file_sandbox = false;
  /// `;`/newline separated write roots. Empty with `file_sandbox` on means the
  /// ordinary receive folder (`~/moLink`).
  std::string file_sandbox_roots;
  /// Where files received from remote devices are stored. Empty means the
  /// platform default (`%USERPROFILE%\moLink` / `~/moLink`). Received files
  /// land under `<download_root>/<remote device id>/<YYYY-MM-DD>/`, and a
  /// change applies to the next transfer; a transfer already running keeps
  /// the destination it resolved at its offer.
  std::string download_root;
  /// Remote terminal (`/ws/terminal`, host PTY). Off by default: a terminal is
  /// full access to the host user's account, so it is an explicit opt-in.
  bool terminal_enabled = false;
  /// Draw the host pointer into the stream. Off by default: the controller's
  /// own cursor moves immediately, while a cursor that travels with the frames
  /// always trails by a frame. Applies to the next capture start.
  bool show_remote_cursor = false;
  /// Whitespace-separated CIDR list for incoming peers. Empty means no
  /// restriction. Loopback is always allowed. Read per connection/request, so
  /// a change applies to the next one and never drops an established session.
  std::string ip_allowlist;
  std::string device_name;

  /// Optional `host[:port]` another device should dial to reach this core when
  /// the one the directory would guess is wrong. A core inside a container or
  /// behind a port mapping reports its own interface address (for example
  /// 172.17.0.4), which no peer on the LAN can reach; the operator sets this to
  /// the address that does work (192.168.2.112:28400) and peers dial straight
  /// to it instead of falling back to a relay.
  std::string advertise;

  /// Host-side AV1 encoding. When on, the capture thread encodes the changed
  /// picture as AV1 and the page paints the core's decode of it.
  bool av1_enabled = true;
  /// True: AV1 is the only picture path, so every changed rectangle is AV1 and
  /// the tile payload is left empty. Tiles are then a pure fallback for
  /// clients that cannot decode AV1. False keeps the older split, where only
  /// large rectangles become AV1 patches on top of a tile frame.
  bool av1_full_frame = true;
  /// "auto" or an id reported by av1_encoder_devices(): "gpu-nvenc" when an
  /// AV1-capable NVIDIA driver is present, "cpu-svt" otherwise.
  std::string av1_device = "auto";
  /// "auto" | "fast" | "balanced" | "quality". Auto scales the SVT-AV1 preset
  /// with the detected logical processors.
  std::string av1_speed = "auto";
  /// 0 = follow the quality preset, otherwise 1..63 (lower is better).
  int av1_qp = 0;
  /// 0 = follow the quality preset, otherwise 1..100 (% of the screen).
  int av1_max_area_percent = 0;
  /// 0 = derive from the CPU, otherwise 1..64 encoder threads.
  int av1_threads = 0;

  /// Host capture keyframe interval in seconds. 0 = off; the built-in 30 s
  /// safety refresh still runs. 1..60 forces a full keyframe at that cadence
  /// (1 s is the most real-time, at a large bandwidth cost).
  int keyframe_interval_seconds = 0;

  /// Host audio send quality: "high" keeps the loopback format (48 kHz
  /// stereo), "balanced" mixes to 24 kHz mono and "low" to 16 kHz mono. No
  /// new codec is involved; a lower tier is simply fewer samples.
  std::string audio_quality = "balanced";

  /// Master switch for the remote directory. Off means LAN/direct only.
  bool server_enabled = true;
  /// Built-in directory is used when this is empty (and the switch is on).
  std::string server_url;
  std::string server_invite;
  /// Optional PEM CA bundle used to verify an HTTPS directory.
  std::string server_ca;
  /// Skip the certificate check when talking to the directory over HTTPS.
  /// Off by default. With it on, any certificate (including a self-signed or
  /// private-CA one) is accepted, so a man in the middle cannot be detected.
  /// Only turn it on in a network you control, e.g. a directory on an
  /// intranet address whose certificate the system trust store does not know.
  bool server_insecure_tls = false;
  /// STUN server for ICE: "host[:port]", empty = built-in default,
  /// "none" disables server-reflexive candidates.
  std::string stun_server;
  /// Address-family policy: disabling IPv6 removes every IPv6 address from
  /// directory dials and ICE candidate gathering. Missing keys in an older
  /// settings file default to enabled / "auto".
  bool net_ipv6_enabled = true;
  /// "auto" (IPv6 head start, then IPv4, periodic re-probe), "ipv6" (always
  /// IPv6 first with the full timeout) or "ipv4" (always IPv4 first, no
  /// re-probe).
  std::string net_family_preference = "auto";
  /// "preset:<name>" or a small image data URL, synced to the directory.
  std::string avatar;

  /// Long-term code: at least 8 characters and must mix letters and digits.
  std::string long_term_code;
  /// Preferred low-delay stream codec: "auto" keeps the hardware-first
  /// ladder; anything else pins that codec when every viewer can decode it
  /// and this host can encode it.
  std::string stream_codec = "auto";
  /// Video path preference: "stream" (the default) pins the low-delay stream,
  /// while the toolbar can still switch to "平铺" by hand. "auto" lets
  /// capture's stream_policy follow the content -- tiles while the screen is
  /// still, the low-delay stream once enough of it keeps moving. "tiles"
  /// never streams. The hysteresis in stream_policy prevents the old
  /// mid-session ping-pong; an old config that still says "mixed" loads as
  /// "auto".
  std::string video_mode = "stream";
  /// Percentage of the screen that must keep moving before the capture
  /// switches from tiles to a low-delay stream. 1..100, default 15. The exit
  /// threshold follows it, so a still screen drops back after the dwell.
  int stream_enter_percent = 15;

  /// Explicit stream knobs. 0 means "take the value from the quality preset",
  /// so the presets keep working exactly as before and only a slider the user
  /// actually moved deviates from them.
  /// Quality: AV1/VP9/H.264 quantizer 1..63 (lower is sharper).
  int stream_qp = 0;
  /// Bitrate ceiling in kbit/s; 0 follows the preset.
  int stream_bitrate_kbps = 0;
  /// Capture rate 1..60; 0 follows the FPS setting the toolbar already sends.
  int stream_fps = 0;
  /// "auto" switches between constant quality and constant bitrate from the
  /// viewer feedback, "cq" always keeps constant quality, "cbr" always caps
  /// the bitrate.
  std::string stream_rate_mode = "auto";
  /// Pixel/colour format override: "" follows the preset, otherwise one of
  /// gray8 (black and white), rgb565 (16-bit), rgb24 or bgra (true colour).
  std::string stream_format;

  /// Temporary code shown on the home page.
  std::string temp_mode = "single";  // "single" | "multi"
  std::string temp_code;
  int temp_uses = 1;
  int temp_remaining = 1;
  /// Each temporary mode can be switched off. The single-use mode may only be
  /// off while a long-term code exists, so a host cannot lock itself out.
  bool single_code_enabled = true;
  bool multi_code_enabled = true;
  /// Epoch day the temporary code was last rotated on (daily rotation).
  long long temp_rotated_day = 0;
};

app_settings load_settings();
void save_settings(const app_settings& settings);

/// The storage root in effect: the persisted choice, or the platform default
/// when the setting is empty.
std::string effective_download_root(const app_settings& settings);

/// Human-readable default name for this machine.
std::string default_device_name();

/// The effective directory URL: empty when disabled, otherwise the custom URL
/// or the built-in default.
std::string effective_server_url(const app_settings& settings);
std::string default_server_url();

/// CA bundle for the effective directory. A user-provided server_ca wins. For
/// the built-in directory there is no public CA to rely on: its certificate is
/// issued by Cloudflare's Origin CA, so the bundled root is written to the
/// config directory and used by default. Custom directories and an empty
/// server_ca keep the system trust store.
std::string effective_server_ca(const app_settings& settings);

}  // namespace molink
