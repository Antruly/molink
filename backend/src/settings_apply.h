#pragma once

#include <string>
#include <vector>

#include "settings.h"
#include "util.h"

namespace molink {

/// How a persisted setting reaches the running subsystems when it is changed
/// through POST /api/settings (or the related endpoint that owns it).
///
/// * `a_immediate`: the running subsystem reads the live value on every
///   request/tick/per-connection decision (or the save handler already pokes
///   it); no restart and no extra apply step is needed.
/// * `b_apply_on_save`: the value is persisted and the save handler must push
///   it to the live subsystem (capture, audio, terminal sessions, existing
///   network sessions) so it takes effect without a restart.
/// * `c_restart_required`: the running process cannot adopt the new value
///   (listener/TLS setup); the save response lists the key in
///   `restart_required` so the UI can show "restart to apply".
enum class setting_apply_kind {
  a_immediate,
  b_apply_on_save,
  c_restart_required,
};

struct setting_audit_entry {
  const char* key;
  setting_apply_kind kind;
  /// Short pointer to the code that makes this true (kept next to the table
  /// so the audit can be reviewed without re-deriving every path).
  const char* evidence;
};

/// One row for every key load_settings()/save_settings() manage.
inline const std::vector<setting_audit_entry>& settings_audit_table() {
  static const std::vector<setting_audit_entry> kTable = {
      // Access / security.
      {"allow_remote_access", setting_apply_kind::a_immediate,
       "api.cpp HTTP middleware + main.cpp on_connection; save closes "
       "non-loopback sessions; on_access_changed rebinds QUIC"},
      {"host_only", setting_apply_kind::a_immediate,
       "main.cpp host_only_mode lambda read per outbound connect/direct"},
      {"allow_web_client", setting_apply_kind::a_immediate,
       "api.cpp loopback/remote web middleware reads settings per request"},
      {"discovery_enabled", setting_apply_kind::a_immediate,
       "api.cpp save calls discovery->set_enabled()"},
      {"allow_access_requests", setting_apply_kind::a_immediate,
       "session_controller.cpp hello path reads auth settings live"},
      {"access_policy", setting_apply_kind::a_immediate,
       "auth setter; new sessions copy the policy, existing keep their mask"},
      {"allow_sync_between_sessions", setting_apply_kind::a_immediate,
       "session_controller.cpp clipboard fan-out reads settings per dispatch"},
      {"encrypt_remote", setting_apply_kind::c_restart_required,
       "transport listener setup; UI marks restart required"},
      {"encrypt_lan", setting_apply_kind::c_restart_required,
       "main.cpp selects TLS/HTTPS listener from startup settings"},
      {"service_desired_running", setting_apply_kind::a_immediate,
       "api.cpp /api/service/* actions apply immediately; startup syncs"},
      {"diag_logs_enabled", setting_apply_kind::a_immediate,
       "session_controller logs action calls diag().set_enabled() live"},
      {"port_forward_enabled", setting_apply_kind::a_immediate,
       "port_forward host reads live callback per open"},
      {"file_sandbox", setting_apply_kind::a_immediate,
       "session_controller file write policy callback reads auth per offer"},
      {"file_sandbox_roots", setting_apply_kind::a_immediate,
       "session_controller file write policy callback reads auth per offer"},
      {"download_root", setting_apply_kind::a_immediate,
       "session_controller default destination provider resolves per offer"},
      {"terminal_enabled", setting_apply_kind::b_apply_on_save,
       "api.cpp save closes all terminal_service sessions when turned off; "
       "new opens read auth live"},
      {"show_remote_cursor", setting_apply_kind::b_apply_on_save,
       "api.cpp save calls capture->set_show_remote_cursor(); backends use "
       "remote_cursor_gate"},
      {"ip_allowlist", setting_apply_kind::b_apply_on_save,
       "HTTP middleware + session hello read live; save drops established "
       "non-compliant sessions"},
      // Capture / encoding.
      {"av1_enabled", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding setter; supervisor reads auth per tick"},
      {"av1_full_frame", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"av1_device", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"av1_speed", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"av1_qp", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"av1_max_area_percent", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"av1_threads", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_av1_settings()"},
      {"keyframe_interval_seconds", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_keyframe_interval_ms()"},
      {"video_mode", setting_apply_kind::b_apply_on_save,
       "supervisor reads auth per tick; immediate capture flags are applied "
       "by t-video-mode-no-tiles' apply_video_choice()"},
      {"stream_enter_percent", setting_apply_kind::a_immediate,
       "api.cpp /api/encoding calls capture->set_stream_enter_percent()"},
      {"stream_codec", setting_apply_kind::b_apply_on_save,
       "api.cpp /api/encoding persists; immediate capture flags/nudge are "
       "applied by t-video-mode-no-tiles' apply_video_choice()"},
      {"stream_qp", setting_apply_kind::b_apply_on_save,
       "auth setter persists; /api/settings applies capture overrides"},
      {"stream_bitrate_kbps", setting_apply_kind::b_apply_on_save,
       "auth setter persists; /api/settings applies capture overrides"},
      {"stream_fps", setting_apply_kind::b_apply_on_save,
       "api.cpp /api/settings applies capture->set_target_fps()"},
      {"stream_rate_mode", setting_apply_kind::b_apply_on_save,
       "api.cpp /api/settings applies capture->set_stream_overrides()"},
      {"stream_format", setting_apply_kind::b_apply_on_save,
       "api.cpp /api/settings applies capture->set_stream_overrides()"},
      // Audio.
      {"audio_quality", setting_apply_kind::a_immediate,
       "api.cpp save calls audio->set_quality(); audio_hub rebuilds Opus "
       "encoder and sends resume with new rate/channels"},
      // Identity / directory.
      {"device_name", setting_apply_kind::a_immediate,
       "API/state, welcome and directory payload read auth settings live"},
      {"advertise", setting_apply_kind::a_immediate,
       "server_client registration/heartbeat payload reads auth live"},
      {"avatar", setting_apply_kind::a_immediate,
       "api.cpp /api/avatar setter; server_client reads auth live"},
      {"server_enabled", setting_apply_kind::a_immediate,
       "api.cpp /api/server calls server->reconfigure()"},
      {"server_url", setting_apply_kind::a_immediate,
       "api.cpp /api/server calls server->reconfigure()"},
      {"server_invite", setting_apply_kind::a_immediate,
       "api.cpp /api/server calls server->reconfigure()"},
      {"server_ca", setting_apply_kind::a_immediate,
       "api.cpp /api/server calls server->reconfigure()"},
      {"server_insecure_tls", setting_apply_kind::a_immediate,
       "server_client rebuilds TLS context per request from auth settings"},
      {"stun_server", setting_apply_kind::a_immediate,
       "p2p_manager refresh_stun() runs before each connect/incoming"},
      {"net_ipv6_enabled", setting_apply_kind::a_immediate,
       "auth setter calls net::apply_dial_settings(); next dial/ICE uses it"},
      {"net_family_preference", setting_apply_kind::a_immediate,
       "auth setter calls net::apply_dial_settings(); next dial/ICE uses it"},
      // Verification codes.
      {"long_term_code", setting_apply_kind::a_immediate,
       "auth_state login reads current code under mutex"},
      {"temp_mode", setting_apply_kind::a_immediate,
       "auth_state view/login read current code state under mutex"},
      {"temp_code", setting_apply_kind::a_immediate,
       "auth_state view/login read current code state under mutex"},
      {"temp_uses", setting_apply_kind::a_immediate,
       "auth_state view/login read current code state under mutex"},
      {"temp_remaining", setting_apply_kind::a_immediate,
       "auth_state view/login read current code state under mutex"},
      {"single_code_enabled", setting_apply_kind::a_immediate,
       "auth_state temp_code_enabled_locked() read live"},
      {"multi_code_enabled", setting_apply_kind::a_immediate,
       "auth_state temp_code_enabled_locked() read live"},
      {"temp_rotated_day", setting_apply_kind::a_immediate,
       "auth_state refresh_daily()/view read current code state live"},
  };
  return kTable;
}

inline const setting_audit_entry* find_setting_audit(const std::string& key) {
  for (const setting_audit_entry& entry : settings_audit_table()) {
    if (key == entry.key) return &entry;
  }
  return nullptr;
}

inline const char* setting_apply_kind_name(setting_apply_kind kind) {
  switch (kind) {
    case setting_apply_kind::a_immediate:
      return "a";
    case setting_apply_kind::b_apply_on_save:
      return "b";
    case setting_apply_kind::c_restart_required:
      return "c";
  }
  return "?";
}

inline bool setting_needs_restart(const std::string& key) {
  const setting_audit_entry* entry = find_setting_audit(key);
  return entry != nullptr &&
         entry->kind == setting_apply_kind::c_restart_required;
}

/// Keys whose stored value differs from the value the running process booted
/// with and which can only take effect after a restart.
inline std::vector<std::string> pending_restart_keys(
    const app_settings& current, const app_settings& boot) {
  std::vector<std::string> keys;
  if (current.encrypt_remote != boot.encrypt_remote) {
    keys.push_back("encrypt_remote");
  }
  if (current.encrypt_lan != boot.encrypt_lan) {
    keys.push_back("encrypt_lan");
  }
  return keys;
}

/// Whether a live session must be closed after a settings save left
/// `allow_remote_access` off. @p peer_ip is `session_info::peer_ip` and
/// @p transport_name is `session_transport::name()`.
///
/// A transport that cannot name its peer fills `peer_ip` with its protocol
/// name (the direct QUIC stream reports "quic"). That placeholder is not a
/// LAN peer: while remote access is off the QUIC listener is bound to
/// loopback, and when the switch flips `on_access_changed` stops and rebinds
/// that listener, dropping its sessions already. Treating the placeholder as
/// a remote address closed the host's own QUIC shell with "LAN access
/// disabled" on every settings save, even one that only changed the audio
/// profile.
inline bool session_closed_on_lan_disable(const std::string& peer_ip,
                                          const char* transport_name) {
  if (peer_ip.empty()) return false;
  if (transport_name != nullptr && peer_ip == transport_name) return false;
  return !is_loopback_peer(peer_ip);
}

}  // namespace molink
