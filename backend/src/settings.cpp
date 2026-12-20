#include "settings.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

#include "download_root.h"
#include "identity.h"
#include "net/dial_settings.h"
#include "platform/host.h"
#include "platform/private_file.h"
#include "util.h"
#include "version.h"
#include "video_mode.h"

namespace molink {
namespace {

namespace fs = std::filesystem;

std::string trim(std::string value) {
  while (!value.empty() &&
         (value.back() == '\r' || value.back() == '\n' || value.back() == ' ' ||
          value.back() == '\t')) {
    value.pop_back();
  }
  std::size_t start = 0;
  while (start < value.size() &&
         (value[start] == ' ' || value[start] == '\t')) {
    ++start;
  }
  return value.substr(start);
}

/// The settings file is line-oriented, so a value that came from a textarea
/// must be flattened before it is written.
std::string single_line(std::string value) {
  for (char& ch : value) {
    if (ch == '\r' || ch == '\n' || ch == '\t') ch = ' ';
  }
  return value;
}

bool parse_bool(const std::string& value, bool fallback) {  if (value == "1" || value == "true" || value == "yes" || value == "on") {
    return true;
  }
  if (value == "0" || value == "false" || value == "no" || value == "off") {
    return false;
  }
  return fallback;
}

int parse_int(const std::string& value, int fallback) {
  try {
    return std::stoi(value);
  } catch (...) {
    return fallback;
  }
}

/// Keys owned by save_settings(): every line for these is rewritten from the
/// current app_settings, so an old copy in the file must not be carried over
/// as an "unknown" line. Kept in sync with the load_settings branches and the
/// stream below.
bool is_managed_setting_key(const std::string& key) {
  static const char* const kManaged[] = {
      "allow_remote_access",
      "host_only",
      "allow_web_client",
      "discovery_enabled",
      "allow_access_requests",
      "access_policy",
      "allow_sync_between_sessions",
      "encrypt_remote",
      "encrypt_lan",
      "service_desired_running",
      "diag_logs_enabled",
      "port_forward_enabled",
      "file_sandbox",
      "file_sandbox_roots",
      "download_root",
      "terminal_enabled",
      "show_remote_cursor",
      "ip_allowlist",
      "av1_enabled",
      "av1_full_frame",
      "av1_device",
      "av1_speed",
      "av1_qp",
      "av1_max_area_percent",
      "av1_threads",
      "keyframe_interval_seconds",
      "audio_quality",
      "device_name",
      "advertise",
      "avatar",
      "server_enabled",
      "server_url",
      "server_invite",
      "server_ca",
      "server_insecure_tls",
      "stun_server",
      "net_ipv6_enabled",
      "net_family_preference",
      "video_mode",
      "stream_enter_percent",
      "stream_codec",
      "stream_qp",
      "stream_bitrate_kbps",
      "stream_fps",
      "stream_rate_mode",
      "stream_format",
      "long_term_code",
      "temp_mode",
      "temp_code",
      "temp_uses",
      "temp_remaining",
      "single_code_enabled",
      "multi_code_enabled",
      "temp_rotated_day",
  };
  for (const char* candidate : kManaged) {
    if (key == candidate) return true;
  }
  return false;
}

/// Cloudflare Origin CA root (https://developers.cloudflare.com/ssl/origin-configuration/origin-ca/).
/// The built-in directory's certificate is issued by this CA; public trust
/// stores do not include it, so the client carries a copy.
constexpr char kDirectoryCaPem[] = R"PEM(-----BEGIN CERTIFICATE-----
MIIEADCCAuigAwIBAgIID+rOSdTGfGcwDQYJKoZIhvcNAQELBQAwgYsxCzAJBgNV
BAYTAlVTMRkwFwYDVQQKExBDbG91ZEZsYXJlLCBJbmMuMTQwMgYDVQQLEytDbG91
ZEZsYXJlIE9yaWdpbiBTU0wgQ2VydGlmaWNhdGUgQXV0aG9yaXR5MRYwFAYDVQQH
Ew1TYW4gRnJhbmNpc2NvMRMwEQYDVQQIEwpDYWxpZm9ybmlhMB4XDTE5MDgyMzIx
MDgwMFoXDTI5MDgxNTE3MDAwMFowgYsxCzAJBgNVBAYTAlVTMRkwFwYDVQQKExBD
bG91ZEZsYXJlLCBJbmMuMTQwMgYDVQQLEytDbG91ZEZsYXJlIE9yaWdpbiBTU0wg
Q2VydGlmaWNhdGUgQXV0aG9yaXR5MRYwFAYDVQQHEw1TYW4gRnJhbmNpc2NvMRMw
EQYDVQQIEwpDYWxpZm9ybmlhMIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKC
AQEAwEiVZ/UoQpHmFsHvk5isBxRehukP8DG9JhFev3WZtG76WoTthvLJFRKFCHXm
V6Z5/66Z4S09mgsUuFwvJzMnE6Ej6yIsYNCb9r9QORa8BdhrkNn6kdTly3mdnykb
OomnwbUfLlExVgNdlP0XoRoeMwbQ4598foiHblO2B/LKuNfJzAMfS7oZe34b+vLB
yrP/1bgCSLdc1AxQc1AC0EsQQhgcyTJNgnG4va1c7ogPlwKyhbDyZ4e59N5lbYPJ
SmXI/cAe3jXj1FBLJZkwnoDKe0v13xeF+nF32smSH0qB7aJX2tBMW4TWtFPmzs5I
lwrFSySWAdwYdgxw180yKU0dvwIDAQABo2YwZDAOBgNVHQ8BAf8EBAMCAQYwEgYD
VR0TAQH/BAgwBgEB/wIBAjAdBgNVHQ4EFgQUJOhTV118NECHqeuU27rhFnj8KaQw
HwYDVR0jBBgwFoAUJOhTV118NECHqeuU27rhFnj8KaQwDQYJKoZIhvcNAQELBQAD
ggEBAHwOf9Ur1l0Ar5vFE6PNrZWrDfQIMyEfdgSKofCdTckbqXNTiXdgbHs+TWoQ
wAB0pfJDAHJDXOTCWRyTeXOseeOi5Btj5CnEuw3P0oXqdqevM1/+uWp0CM35zgZ8
VD4aITxity0djzE6Qnx3Syzz+ZkoBgTnNum7d9A66/V636x4vTeqbZFBr9erJzgz
hhurjcoacvRNhnjtDRM0dPeiCJ50CP3wEYuvUzDHUaowOsnLCjQIkWbR7Ni6KEIk
MOz2U0OBSif3FTkhCgZWQKOOLo1P42jHC3ssUZAtVNXrCk3fw9/E15k8NPkBazZ6
0iykLhH1trywrKRMVw67F44IE8Y=
-----END CERTIFICATE-----
)PEM";

/// Marks a settings file that a host-only build has already written. Until the
/// marker exists, a persisted `host_only=0` may be a leftover from the full
/// product (or from a release that predates the host-only default), so the
/// compiled default wins once. After the host-only core saves anything, the
/// file is the user's: turning host_only off persists.
constexpr char kHostOnlyBuildMarker[] = "host_only_build";

bool host_only_choice_recorded(const std::string& dir) {
  if (dir.empty()) return false;
  std::error_code ec;
  return fs::exists(fs::path(dir) / kHostOnlyBuildMarker, ec);
}

/// Write the bundled CA into the config directory (where the process can read
/// it) and return its path. Returns empty when the directory is unwritable.
std::string bundled_directory_ca() {
  const std::string dir = config_directory();
  if (dir.empty()) return std::string();
  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path path = fs::path(dir) / "directory-ca.pem";
  const std::string pem(kDirectoryCaPem);
  std::ifstream existing(path, std::ios::binary);
  if (existing) {
    const std::string current((std::istreambuf_iterator<char>(existing)),
                              std::istreambuf_iterator<char>());
    if (current == pem) return path.string();
  }
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return std::string();
  out << pem;
  out.close();
  if (!out) return std::string();
  return path.string();
}

}  // namespace

std::string default_server_url() { return MOLINK_DEFAULT_SERVER_URL; }

std::string effective_download_root(const app_settings& settings) {
  return resolve_download_root(settings.download_root);
}

std::string effective_server_url(const app_settings& settings) {
  if (!settings.server_enabled) return std::string();
  const std::string custom = trim(settings.server_url);
  return custom.empty() ? default_server_url() : custom;
}

std::string effective_server_ca(const app_settings& settings) {
  const std::string custom = trim(settings.server_ca);
  if (!custom.empty()) return custom;
  if (effective_server_url(settings) != default_server_url()) {
    return std::string();
  }
  return bundled_directory_ca();
}

std::string default_device_name() { return platform::device_name(); }

app_settings load_settings() {
  app_settings settings;
  settings.device_name = default_device_name();

  const std::string dir = config_directory();
  if (dir.empty()) return settings;
  std::ifstream stream(fs::path(dir) / "settings");
  if (!stream) return settings;

  std::string line;
  while (std::getline(stream, line)) {
    line = trim(std::move(line));
    if (line.empty() || line[0] == '#') continue;
    const std::size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string key = trim(line.substr(0, eq));
    const std::string value = trim(line.substr(eq + 1));
    if (key == "allow_remote_access") {
      settings.allow_remote_access = parse_bool(value, false);
    } else if (key == "host_only") {
      // A host-only build defaults the missing/invalid value on; an explicit
      // value in the file still wins (the user may turn the mode off).
      settings.host_only = parse_bool(value, default_host_only());
    } else if (key == "allow_web_client") {
      settings.allow_web_client = parse_bool(value, false);
    } else if (key == "discovery_enabled") {
      settings.discovery_enabled = parse_bool(value, false);
    } else if (key == "allow_access_requests") {
      settings.allow_access_requests = parse_bool(value, true);
    } else if (key == "access_policy") {
      if (value == "full" || value == "view_only" || value == "assist") {
        settings.access_policy = value;
      }
    } else if (key == "allow_sync_between_sessions") {
      settings.allow_sync_between_sessions = parse_bool(value, false);
    } else if (key == "encrypt_remote") {
      settings.encrypt_remote = parse_bool(value, true);
    } else if (key == "encrypt_lan") {
      settings.encrypt_lan = parse_bool(value, false);
    } else if (key == "service_desired_running") {
      settings.service_desired_running = parse_bool(value, true);
    } else if (key == "diag_logs_enabled") {
      settings.diag_logs_enabled = parse_bool(value, true);
    } else if (key == "port_forward_enabled") {
      settings.port_forward_enabled = parse_bool(value, false);
    } else if (key == "file_sandbox") {
      settings.file_sandbox = parse_bool(value, false);
    } else if (key == "file_sandbox_roots") {
      settings.file_sandbox_roots = value;
    } else if (key == "download_root") {
      settings.download_root = value;
    } else if (key == "terminal_enabled") {
      settings.terminal_enabled = parse_bool(value, false);
    } else if (key == "show_remote_cursor") {
      settings.show_remote_cursor = parse_bool(value, false);
    } else if (key == "ip_allowlist") {
      settings.ip_allowlist = value;
    } else if (key == "av1_enabled") {
      settings.av1_enabled = parse_bool(value, true);
    } else if (key == "av1_full_frame") {
      settings.av1_full_frame = parse_bool(value, true);
    } else if (key == "av1_device") {
      settings.av1_device = value.empty() ? "auto" : value;
    } else if (key == "av1_speed") {
      if (value == "auto" || value == "fast" || value == "balanced" ||
          value == "quality") {
        settings.av1_speed = value;
      }
    } else if (key == "av1_qp") {
      settings.av1_qp = parse_int(value, 0);
    } else if (key == "av1_max_area_percent") {
      settings.av1_max_area_percent = parse_int(value, 0);
    } else if (key == "av1_threads") {
      settings.av1_threads = parse_int(value, 0);
    } else if (key == "keyframe_interval_seconds") {
      settings.keyframe_interval_seconds = parse_int(value, 0);
    } else if (key == "audio_quality") {
      if (value == "high" || value == "balanced" || value == "low") {
        settings.audio_quality = value;
      }
    } else if (key == "device_name") {
      if (!value.empty()) settings.device_name = value;
    } else if (key == "advertise") {
      settings.advertise = value;
    } else if (key == "server_enabled") {
      settings.server_enabled = parse_bool(value, true);
    } else if (key == "avatar") {
      settings.avatar = value;
    } else if (key == "server_url") {
      settings.server_url = value;
    } else if (key == "server_invite") {
      settings.server_invite = value;
    } else if (key == "server_ca") {
      settings.server_ca = value;
    } else if (key == "server_insecure_tls") {
      settings.server_insecure_tls = parse_bool(value, false);
    } else if (key == "stun_server") {
      settings.stun_server = value;
    } else if (key == "net_ipv6_enabled") {
      settings.net_ipv6_enabled = parse_bool(value, true);
    } else if (key == "net_family_preference") {
      net::dial_family_preference preference;
      if (net::parse_dial_family_preference(value, preference)) {
        settings.net_family_preference =
            net::dial_family_preference_name(preference);
      }
    } else if (key == "stream_enter_percent") {
      settings.stream_enter_percent = parse_int(value, 15);
    } else if (key == "video_mode") {
      // "auto", the legacy "mixed" spelling and an unknown value all mean the
      // adaptive path. Only "stream" and "tiles" pin a fixed one.
      settings.video_mode = normalize_video_mode(value);
    } else if (key == "stream_qp") {
      settings.stream_qp = parse_int(value, 0);
    } else if (key == "stream_bitrate_kbps") {
      settings.stream_bitrate_kbps = parse_int(value, 0);
    } else if (key == "stream_fps") {
      settings.stream_fps = parse_int(value, 0);
    } else if (key == "stream_rate_mode") {
      if (value == "auto" || value == "cq" || value == "cbr") {
        settings.stream_rate_mode = value;
      }
    } else if (key == "stream_format") {
      if (value == "gray8" || value == "rgb565" || value == "rgb24" ||
          value == "bgra" || value == "raw") {
        settings.stream_format = value;
      }
    } else if (key == "stream_codec") {
      // "tiles" is the explicit manual "平铺" choice; persist it like
      // auth_state::set_stream_codec does instead of silently loading "auto".
      if (value == "auto" || value == "tiles" || value == "av1" ||
          value == "h264" || value == "vp9" || value == "vp8") {
        settings.stream_codec = value;
      }
    } else if (key == "long_term_code") {
      settings.long_term_code = value;
    } else if (key == "temp_mode") {
      if (value == "single" || value == "multi") settings.temp_mode = value;
    } else if (key == "temp_code") {
      settings.temp_code = value;
    } else if (key == "temp_uses") {
      settings.temp_uses = parse_int(value, 1);
    } else if (key == "temp_remaining") {
      settings.temp_remaining = parse_int(value, -1);
    } else if (key == "single_code_enabled") {
      settings.single_code_enabled = parse_bool(value, true);
    } else if (key == "multi_code_enabled") {
      settings.multi_code_enabled = parse_bool(value, true);
    } else if (key == "temp_rotated_day") {
      settings.temp_rotated_day = parse_int(value, 0);
    }
  }
  if (settings.temp_uses < 1) settings.temp_uses = 1;
  if (settings.temp_uses > 10000) settings.temp_uses = 10000;
  if (settings.temp_remaining > settings.temp_uses) {
    settings.temp_remaining = settings.temp_uses;
  }
  if (settings.av1_qp < 0 || settings.av1_qp > 63) settings.av1_qp = 0;
  if (settings.av1_max_area_percent < 0 ||
      settings.av1_max_area_percent > 100) {
    settings.av1_max_area_percent = 0;
  }
  if (settings.av1_threads < 0 || settings.av1_threads > 64) {
    settings.av1_threads = 0;
  }
  if (settings.keyframe_interval_seconds < 0 ||
      settings.keyframe_interval_seconds > 60) {
    settings.keyframe_interval_seconds = 0;
  }
  if (settings.stream_enter_percent < 1 ||
      settings.stream_enter_percent > 100) {
    settings.stream_enter_percent = 15;
  }
  // Discovery cannot be on without remote access.
  if (!settings.allow_remote_access) settings.discovery_enabled = false;
  // A host-only build that has never written this file cannot have produced
  // the persisted host_only value: it was left by the full product or by an
  // older release. Start in host-only mode once; the first save writes the
  // marker, after which an explicit `host_only=0` is the user's choice.
  if (default_host_only() && !host_only_choice_recorded(dir)) {
    settings.host_only = true;
  }
  return settings;
}

void save_settings(const app_settings& settings) {
  const std::string dir = config_directory();
  if (dir.empty()) return;

  std::error_code ec;
  fs::create_directories(dir, ec);
  const fs::path path = fs::path(dir) / "settings";

  // The port-forward manager persists its rows as `port_mapping=` lines in
  // this same file. They are not part of app_settings, so carry them across a
  // settings rewrite instead of dropping the user's mappings whenever an
  // unrelated setting changes. Unknown keys (for example one written by a
  // newer release, or a user's own note) are carried across too: a legacy
  // file missing the two network keys must not lose anything else on save.
  std::vector<std::string> port_mapping_lines;
  std::vector<std::string> unknown_setting_lines;
  {
    std::ifstream existing(path, std::ios::binary);
    std::string line;
    while (std::getline(existing, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const std::string trimmed = trim(line);
      if (trimmed.rfind("port_mapping=", 0) == 0) {
        port_mapping_lines.push_back(trimmed);
        continue;
      }
      const std::size_t eq = trimmed.find('=');
      if (eq == std::string::npos || eq == 0 || trimmed[0] == '#') continue;
      const std::string key = trim(trimmed.substr(0, eq));
      if (key.empty() || is_managed_setting_key(key)) continue;
      unknown_setting_lines.push_back(trimmed);
    }
  }

  std::ostringstream stream;
  stream << "# moLink settings. Contains secrets; keep this file private.\n";
  stream << "allow_remote_access=" << (settings.allow_remote_access ? 1 : 0)
         << "\n";
  stream << "host_only=" << (settings.host_only ? 1 : 0) << "\n";
  stream << "allow_web_client=" << (settings.allow_web_client ? 1 : 0) << "\n";
  stream << "discovery_enabled=" << (settings.discovery_enabled ? 1 : 0)
         << "\n";
  stream << "allow_access_requests="
         << (settings.allow_access_requests ? 1 : 0) << "\n";
  stream << "access_policy=" << settings.access_policy << "\n";
  stream << "allow_sync_between_sessions="
         << (settings.allow_sync_between_sessions ? 1 : 0) << "\n";
  stream << "encrypt_remote=" << (settings.encrypt_remote ? 1 : 0) << "\n";
  stream << "encrypt_lan=" << (settings.encrypt_lan ? 1 : 0) << "\n";
  stream << "service_desired_running="
         << (settings.service_desired_running ? 1 : 0) << "\n";
  stream << "diag_logs_enabled=" << (settings.diag_logs_enabled ? 1 : 0)
         << "\n";
  stream << "port_forward_enabled="
         << (settings.port_forward_enabled ? 1 : 0) << "\n";
  stream << "file_sandbox=" << (settings.file_sandbox ? 1 : 0) << "\n";
  stream << "file_sandbox_roots=" << settings.file_sandbox_roots << "\n";
  stream << "download_root=" << single_line(settings.download_root) << "\n";
  stream << "terminal_enabled="
         << (settings.terminal_enabled ? 1 : 0) << "\n";
  stream << "show_remote_cursor="
         << (settings.show_remote_cursor ? 1 : 0) << "\n";
  // The settings file is line-oriented; a textarea's newlines become spaces.
  stream << "ip_allowlist=" << single_line(settings.ip_allowlist) << "\n";
  stream << "av1_enabled=" << (settings.av1_enabled ? 1 : 0) << "\n";
  stream << "av1_full_frame=" << (settings.av1_full_frame ? 1 : 0) << "\n";
  stream << "av1_device=" << settings.av1_device << "\n";
  stream << "av1_speed=" << settings.av1_speed << "\n";
  stream << "av1_qp=" << settings.av1_qp << "\n";
  stream << "av1_max_area_percent=" << settings.av1_max_area_percent << "\n";
  stream << "av1_threads=" << settings.av1_threads << "\n";
  stream << "keyframe_interval_seconds="
         << settings.keyframe_interval_seconds << "\n";
  stream << "audio_quality=" << settings.audio_quality << "\n";
  stream << "device_name=" << settings.device_name << "\n";
  stream << "advertise=" << single_line(settings.advertise) << "\n";
  stream << "avatar=" << settings.avatar << "\n";
  stream << "server_enabled=" << (settings.server_enabled ? 1 : 0) << "\n";
  stream << "server_url=" << settings.server_url << "\n";
  stream << "server_invite=" << settings.server_invite << "\n";
  stream << "server_ca=" << settings.server_ca << "\n";
  stream << "server_insecure_tls="
         << (settings.server_insecure_tls ? 1 : 0) << "\n";
  stream << "stun_server=" << settings.stun_server << "\n";
  stream << "net_ipv6_enabled=" << (settings.net_ipv6_enabled ? 1 : 0)
         << "\n";
  {
    net::dial_family_preference preference = net::dial_family_preference::automatic;
    if (!net::parse_dial_family_preference(settings.net_family_preference,
                                           preference)) {
      preference = net::dial_family_preference::automatic;
    }
    stream << "net_family_preference="
           << net::dial_family_preference_name(preference) << "\n";
  }
  stream << "video_mode=" << settings.video_mode << "\n";
  stream << "stream_enter_percent=" << settings.stream_enter_percent << "\n";
  stream << "stream_codec=" << settings.stream_codec << "\n";
  stream << "stream_qp=" << settings.stream_qp << "\n";
  stream << "stream_bitrate_kbps=" << settings.stream_bitrate_kbps << "\n";
  stream << "stream_fps=" << settings.stream_fps << "\n";
  stream << "stream_rate_mode=" << settings.stream_rate_mode << "\n";
  stream << "stream_format=" << settings.stream_format << "\n";
  stream << "long_term_code=" << settings.long_term_code << "\n";
  stream << "temp_mode=" << settings.temp_mode << "\n";
  stream << "temp_code=" << settings.temp_code << "\n";
  stream << "temp_uses=" << settings.temp_uses << "\n";
  stream << "temp_remaining=" << settings.temp_remaining << "\n";
  stream << "single_code_enabled=" << (settings.single_code_enabled ? 1 : 0)
         << "\n";
  stream << "multi_code_enabled=" << (settings.multi_code_enabled ? 1 : 0)
         << "\n";
  stream << "temp_rotated_day=" << settings.temp_rotated_day << "\n";
  for (const std::string& line : port_mapping_lines) {
    stream << line << "\n";
  }
  for (const std::string& line : unknown_setting_lines) {
    stream << line << "\n";
  }
  std::string write_error;
  platform::write_private_file(path_to_utf8(path), stream.str(), write_error);
  // Ownership of the host_only default: only a host-only build records this,
  // and nothing removes it. The full product keeps ignoring the file.
  if (default_host_only()) {
    std::ofstream marker(fs::path(dir) / kHostOnlyBuildMarker,
                         std::ios::binary | std::ios::trunc);
    if (marker) marker << "1\n";
  }
}

}  // namespace molink
