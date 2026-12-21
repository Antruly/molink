#include "api.h"

#include "audio/audio.h"
#include "diag_log.h"
#include "service_control.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <webapp/uvcpp_web_app.h>
#include <webapp/uvcpp_web_json.h>

#ifndef MOLINK_HAVE_NVENC
#define MOLINK_HAVE_NVENC 0
#endif
#if MOLINK_HAVE_NVENC
#include "capture/nvenc_av1_encoder.h"
#endif

#include "clipboard/clipboard_counters.h"
#include "clipboard/clipboard_image.h"
#include "clipboard_stage.h"
#include "clipboard_virtual.h"
#include "clipboard/virtual_mount.h"
#include "config.h"
#include "directory_listing.h"
#include "discovery.h"
#include "download_root.h"
#include "identity.h"
#include "net/dial_settings.h"
#include "net/ip_allowlist.h"
#include "p2p/p2p_manager.h"
#include "platform/paths.h"
#include "platform/display_session.h"
#include "platform/platform.h"
#include "portmap_api.h"
#include "capture/pipeline_stats.h"
#include "capture/replay_policy.h"
#include "capture/stream_routing.h"
#include "capture/video_push.h"
#include "protocol/hello_version.h"
#include "server_status_json.h"
#include "session_controller.h"
#include "settings_apply.h"
#include "video_mode.h"
#include "stats/cpu_usage.h"
#include "stats/host_stats.h"
#include "transport/dataplane.h"
#include "ui_store.h"
#include "util.h"
#include "version.h"
#include "platform/host.h"
#include "platform/net_addresses.h"
#include "platform/process_cpu.h"
#include "platform/process_memory.h"

namespace molink {
namespace {

/// The clipboard is an asynchronous X11/Win32 conversation, but the HTTP
/// handler runs on the loop thread. Keep the last answered file list here:
/// each poll starts a background refresh and returns the previous snapshot,
/// so a slow clipboard owner never stalls frames or input.
struct clipboard_files_snapshot {
  std::mutex mutex;
  std::vector<clipboard_file> files;
  uint64_t version = 0;
  std::atomic<bool> fetching{false};
};

/// The monitor layout as the host APIs report it: count/current/width/height/
/// scale plus the same list a welcome carries. An empty `items` means the
/// backend cannot enumerate (Wayland portal without a layout), which must not
/// look like one screen. `/api/stats`, `/api/state`, `/api/device` and
/// `/api/info` all call this one helper so they cannot drift apart.
uvcpp::uvcpp_json display_layout_json(
    const std::shared_ptr<capture_source>& capture) {
  const std::vector<display_info> displays = capture->displays();
  const display_info current = capture->current_display_info();
  const int current_index = capture->current_display();
  uvcpp::uvcpp_json display;
  display["count"] = displays.size();
  display["current"] = current_index;
  display["width"] = current.width;
  display["height"] = current.height;
  display["scale"] = current.scale;
  display["items"] = uvcpp::uvcpp_json::array();
  for (const display_info& item : displays) {
    uvcpp::uvcpp_json monitor;
    monitor["index"] = item.index;
    monitor["name"] = item.name;
    monitor["width"] = item.width;
    monitor["height"] = item.height;
    monitor["primary"] = item.primary;
    monitor["current"] = item.index == current_index;
    display["items"].push_back(std::move(monitor));
  }
  return display;
}

/// The `session_type` string this API publishes, back in the enum the platform
/// layer reasons about. Anything unexpected stays unknown rather than guessed.
display::session_type session_type_from_name(const std::string& name) {
  if (name == "wayland") return display::session_type::wayland;
  if (name == "x11") return display::session_type::x11;
  return display::session_type::unknown;
}

std::shared_ptr<clipboard_files_snapshot> clipboard_snapshot() {
  static auto snapshot = std::make_shared<clipboard_files_snapshot>();
  return snapshot;
}

/// Same asynchronous snapshot for the clipboard image. Encoding a CF_DIB to
/// PNG can take milliseconds, so the poll must not run it on the HTTP loop.
struct clipboard_image_snapshot {
  std::mutex mutex;
  std::vector<uint8_t> png;
  std::string hash;
  uint64_t version = 0;
  uint64_t source_bytes = 0;
  bool too_large = false;
  std::atomic<bool> fetching{false};
};

std::shared_ptr<clipboard_image_snapshot> clipboard_image_state() {
  static auto snapshot = std::make_shared<clipboard_image_snapshot>();
  return snapshot;
}

void refresh_clipboard_image(const std::shared_ptr<clipboard_service>& service) {
  if (!service) return;
  const auto snapshot = clipboard_image_state();
  bool expected = false;
  if (!snapshot->fetching.compare_exchange_strong(expected, true)) return;
  service->request_image([snapshot](clipboard_image image) {
    {
      std::lock_guard<std::mutex> lock(snapshot->mutex);
      snapshot->png = std::move(image.png);
      snapshot->hash = snapshot->png.empty()
                           ? std::string()
                           : clipboard_image_hash(snapshot->png);
      snapshot->source_bytes = image.source_bytes;
      snapshot->too_large = image.too_large;
      ++snapshot->version;
    }
    snapshot->fetching.store(false);
  });
}

/// The image this core just applied from a remote clipboard. The page's
/// image poll skips it, exactly like the file echo table.
struct clipboard_image_echo {
  std::mutex mutex;
  std::string hash;
  uint64_t at = 0;
};

std::shared_ptr<clipboard_image_echo> clipboard_image_echoes() {
  static auto echo = std::make_shared<clipboard_image_echo>();
  return echo;
}

void remember_clipboard_image_echo(const std::string& hash) {
  if (hash.empty()) return;
  const auto echo = clipboard_image_echoes();
  std::lock_guard<std::mutex> lock(echo->mutex);
  echo->hash = hash;
  echo->at = now_ms();
}

bool clipboard_image_is_echo(const std::string& hash) {
  if (hash.empty()) return false;
  constexpr uint64_t kImageEchoTtlMs = 2ull * 60 * 1000;
  const auto echo = clipboard_image_echoes();
  const uint64_t now = now_ms();
  std::lock_guard<std::mutex> lock(echo->mutex);
  if (echo->hash != hash) return false;
  return now >= echo->at && now - echo->at < kImageEchoTtlMs;
}

/// Paths this core has just written to its own clipboard by applying a staged
/// remote selection. The page's local-file sync reads /api/clipboard-files;
/// marking these entries prevents it from offering the same files straight
/// back to the remote (the (1)(2) echo loop). Entries expire after the same
/// two minutes the page-side echo table uses.
struct clipboard_echo_marks {
  std::mutex mutex;
  std::map<std::string, uint64_t> applied;
};

constexpr uint64_t kClipboardEchoTtlMs = 2ull * 60 * 1000;
constexpr std::size_t kClipboardEchoMax = 64;

std::shared_ptr<clipboard_echo_marks> clipboard_echoes() {
  static auto marks = std::make_shared<clipboard_echo_marks>();
  return marks;
}

namespace fs = std::filesystem;


void remember_clipboard_echoes(const std::vector<std::string>& paths) {
  const auto marks = clipboard_echoes();
  const uint64_t now = now_ms();
  std::lock_guard<std::mutex> lock(marks->mutex);
  for (const std::string& path : paths) {
    marks->applied[platform::echo_path_key(path)] = now;
  }
  for (auto it = marks->applied.begin(); it != marks->applied.end();) {
    if (now > it->second && now - it->second >= kClipboardEchoTtlMs) {
      it = marks->applied.erase(it);
    } else {
      ++it;
    }
  }
  while (marks->applied.size() > kClipboardEchoMax) {
    auto oldest = marks->applied.begin();
    for (auto it = marks->applied.begin(); it != marks->applied.end(); ++it) {
      if (it->second < oldest->second) oldest = it;
    }
    marks->applied.erase(oldest);
  }
}

bool clipboard_echo_path(const std::string& path) {
  // A virtual clipboard mount outlives the two-minute echo window (a user may
  // paste much later), so every path under it is permanently ours. Without
  // this the local->remote poll would upload the mount back to the host.
  const std::string virtual_root = platform::clipboard_virtual_directory();
  if (!virtual_root.empty()) {
    const std::string prefix = virtual_root + "/";
    if (path.size() > prefix.size() && path.compare(0, prefix.size(), prefix) == 0) {
      return true;
    }
  }
  const auto marks = clipboard_echoes();
  const uint64_t now = now_ms();
  std::lock_guard<std::mutex> lock(marks->mutex);
  const auto it = marks->applied.find(platform::echo_path_key(path));
  if (it == marks->applied.end()) return false;
  return now >= it->second && now - it->second < kClipboardEchoTtlMs;
}

std::string clipboard_file_id(const clipboard_file& file) {
  uint64_t hash = 1469598103934665603ull;
  const std::string key =
      file.path + "|" + std::to_string(file.size);
  for (const unsigned char byte : key) {
    hash ^= byte;
    hash *= 1099511628211ull;
  }
  char buffer[17] = {};
  std::snprintf(buffer, sizeof(buffer), "%016llx",
                static_cast<unsigned long long>(hash));
  return buffer;
}

void refresh_clipboard_files(
    const std::shared_ptr<clipboard_service>& service) {
  if (!service) return;
  const auto snapshot = clipboard_snapshot();
  bool expected = false;
  if (!snapshot->fetching.compare_exchange_strong(expected, true)) return;
  service->request_files([snapshot](std::vector<clipboard_file> files) {
    {
      std::lock_guard<std::mutex> lock(snapshot->mutex);
      snapshot->files = std::move(files);
      ++snapshot->version;
    }
    snapshot->fetching.store(false);
  });
}

using uvcpp::uvcpp_json;
using uvcpp::uvcpp_web_next;
using uvcpp::uvcpp_web_request;
using uvcpp::uvcpp_web_response;

bool origin_allowed(const std::string& origin) {
  // The shell loads the core's own origin, so only the Vite dev server needs
  // to be allowed here.
  return origin == "http://localhost:1420" ||
         origin == "http://127.0.0.1:1420";
}

std::string bearer_token(const uvcpp_web_request& req) {
  std::string supplied = req.header("X-MoLink-Token");
  if (!supplied.empty()) return supplied;
  const std::string authz = req.header("Authorization");
  const std::string prefix = "Bearer ";
  if (authz.compare(0, prefix.size(), prefix) == 0) {
    return authz.substr(prefix.size());
  }
  return std::string();
}

/// The settings page is open to an authenticated remote session. Whoever holds
/// a session token can already drive this desktop, so answering its settings
/// request with 403 only leaves the phone/browser staring at an empty page.
/// An unauthenticated remote peer is still refused (and the /api/*
/// bearer-token middleware has already rejected one that reached a route that
/// is not exempt from it).
bool remote_ok(const uvcpp_web_request& req, const api_deps& deps) {
  if (is_loopback_peer(req.peer_ip())) return true;
  return deps.auth && deps.auth->valid_session(bearer_token(req));
}

/// One diagnostic line per successful remote settings change. Only the peer,
/// the path and the setting names are recorded: never the new value, which may
/// be a lockout code or a path that names someone. Loopback writes are not
/// logged here; the local user already knows what they changed.
void log_remote_setting_change(const uvcpp_web_request& req,
                               const std::string& key) {
  if (is_loopback_peer(req.peer_ip())) return;
  std::vector<diag_field> fields;
  fields.push_back({"peer", req.peer_ip()});
  fields.push_back({"path", req.path()});
  fields.push_back({"key", key});
  diag().log(diag_level::info, "settings.remote", "remote settings changed",
             fields);
}

long current_pid() { return platform::process_id(); }

int effective_port(const api_deps& deps) {
  if (deps.bound_port) {
    const int port = deps.bound_port->load();
    if (port > 0) return port;
  }
  return deps.config.port;
}

/// Writes the shared 429/403 response for a throttled address. Returns true
/// when a response was sent.
bool reject_throttled(uvcpp_web_response& resp, int delay) {
  if (delay == 0) return false;
  uvcpp_json body;
  body["type"] = "error";
  if (delay < 0) {
    body["code"] = "ip_banned";
    body["message"] = "this address is blocked after repeated failures";
    resp.status(403).json(body);
  } else {
    body["code"] = "too_many_attempts";
    body["message"] = "too many failed attempts; wait before trying again";
    body["retry_after"] = delay;
    resp.set_header("Retry-After", std::to_string(delay));
    resp.status(429).json(body);
  }
  resp.end();
  return true;
}

uint64_t uptime_ms(uint64_t started) {
  const uint64_t now = now_ms();
  return now > started ? now - started : 0;
}

int stage_status_code(stage_error error) {
  switch (error) {
    case stage_error::unavailable:
      return 503;
    case stage_error::bad_request:
      return 400;
    case stage_error::not_found:
      return 404;
    case stage_error::conflict:
      return 409;
    case stage_error::too_large:
      return 413;
    case stage_error::io_error:
      return 500;
    case stage_error::apply_failed:
      return 409;
    case stage_error::none:
      break;
  }
  return 500;
}

const char* stage_error_code(stage_error error) {
  switch (error) {
    case stage_error::unavailable:
      return "stage_unavailable";
    case stage_error::bad_request:
      return "bad_stage_request";
    case stage_error::not_found:
      return "unknown_stage";
    case stage_error::conflict:
      return "offset_mismatch";
    case stage_error::too_large:
      return "file_too_large";
    case stage_error::io_error:
      return "stage_io_error";
    case stage_error::apply_failed:
      return "clipboard_apply_failed";
    case stage_error::none:
      break;
  }
  return "stage_failed";
}

void send_stage_error(uvcpp_web_response& resp, stage_error error) {
  uvcpp_json body;
  body["code"] = stage_error_code(error);
  resp.status(stage_status_code(error)).json(body);
  resp.end();
}

/// Strict decimal parse: no sign, no whitespace, no trailing characters.
bool parse_offset(const std::string& text, uint64_t& value) {
  if (text.empty()) return false;
  uint64_t out = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(c - '0');
    if (out > (UINT64_MAX - digit) / 10) return false;
    out = out * 10 + digit;
  }
  value = out;
  return true;
}

uvcpp_json fs_entry_json(const fslist::entry& entry) {
  uvcpp_json item;
  item["name"] = entry.name;
  item["dir"] = entry.dir;
  item["size"] = entry.dir ? 0 : entry.size;
  item["mtime"] = entry.mtime;
  item["hidden"] = entry.hidden;
  item["system"] = entry.system;
  item["link"] = entry.link;
  if (!entry.error.empty()) item["error"] = entry.error;
  return item;
}

uvcpp_json fs_root_json(const fslist::root& root) {
  uvcpp_json item;
  item["name"] = root.name;
  item["path"] = root.path;
  item["kind"] = fslist::root_kind_name(root.kind);
  return item;
}

uvcpp_json fs_roots_json(const std::vector<fslist::root>& roots) {
  uvcpp_json array = uvcpp_json::array();
  for (const fslist::root& root : roots) array.push_back(fs_root_json(root));
  return array;
}

/// Resolve a path for the loopback-only local file routes. Unlike the remote
/// file channel this has always allowed any absolute path; the loopback peer
/// check is what keeps a remote page away from these routes.
std::optional<std::filesystem::path> local_absolute_path(
    const std::string& raw) {
  const std::string home = platform::home_directory();
  if (raw.empty()) return path_from_utf8(home);
  const std::optional<std::string> normalized =
      fslist::normalize_browse_path(raw, home);
  if (!normalized) return std::nullopt;
  return path_from_utf8(*normalized);
}

/// The Host header without a port, lowercased. `[::1]:28418` becomes `::1`.
std::string host_header_name(const std::string& host) {
  std::string name = host;
  if (!name.empty() && name.front() == '[') {
    const std::size_t close = name.find(']');
    if (close != std::string::npos) name = name.substr(1, close - 1);
  } else {
    const std::size_t colon = name.find(':');
    // A second colon means this is a bare IPv6 literal, not host:port.
    if (colon != std::string::npos && name.find(':', colon + 1) ==
                                          std::string::npos) {
      name.resize(colon);
    }
  }
  for (char& ch : name) ch = static_cast<char>(std::tolower(
      static_cast<unsigned char>(ch)));
  return name;
}

/// /api/device answers without the per-launch client token so a desktop shell
/// can adopt a core it did not spawn (the moLinkSession service/helper owns
/// one in the user session). The handler has always been loopback-only; also
/// requiring a loopback Host closes the DNS-rebinding path that the client
/// token used to guard, where a remote page resolving to 127.0.0.1 would be
/// same-origin and could read the token.
bool loopback_host_header(const uvcpp_web_request& req) {
  const std::string host = req.header("Host");
  return !host.empty() && is_loopback_host(host_header_name(host));
}

// ---- Controller-side port mapping API helpers ---------------------------
// The routes below are thin: parsing and vocabulary live here, and the
// library-free decisions are in portmap_api.{h,cpp} so the core tests can
// cover them without starting a web server.
uvcpp_json port_mapping_json(const port_mapping& mapping) {
  uvcpp_json item;
  item["id"] = mapping.id;
  item["listen_host"] = mapping.listen_host;
  item["listen_port"] = mapping.listen_port;
  item["target_host"] = mapping.target_host;
  item["target_port"] = mapping.target_port;
  item["enabled"] = mapping.enabled;
  item["listening"] = mapping.listening;
  item["bytes_in"] = mapping.bytes_in;
  item["bytes_out"] = mapping.bytes_out;
  item["last_error"] = mapping.last_error;
  return item;
}

void send_portmap_error(uvcpp_web_response& resp, portmap_error error) {
  uvcpp_json body;
  body["code"] = portmap_error_code(error);
  body["message"] = portmap_error_message(error);
  resp.status(portmap_error_http_status(error)).json(body);
  resp.end();
}

/// Integral JSON number in `long long` range. Ports arrive as JSON numbers,
/// but a client that sends 3306.0 is accepted while 3306.5 is not.
bool json_integral(const uvcpp_json& body, const char* key, long long& out) {
  const auto it = body.find(key);
  if (it == body.end() || !it->is_number()) return false;
  const double value = it->get<double>();
  if (value < -9.0e15 || value > 9.0e15) return false;
  const long long integer = static_cast<long long>(value);
  if (static_cast<double>(integer) != value) return false;
  out = integer;
  return true;
}

bool json_host(const uvcpp_json& body, const char* key, std::string& out,
               bool& present) {
  const auto it = body.find(key);
  present = it != body.end();
  if (!present) return true;
  if (!it->is_string()) return false;
  out = it->get<std::string>();
  return true;
}

bool parse_mapping_id(const std::string* text, uint64_t& id) {
  if (text == nullptr || text->empty()) return false;
  char* end = nullptr;
  const unsigned long long value = std::strtoull(text->c_str(), &end, 10);
  if (end == nullptr || *end != '\0' || value == 0) return false;
  id = static_cast<uint64_t>(value);
  return true;
}

}  // namespace

void register_http_routes(uvcpp::uvcpp_web_app& app, const api_deps& deps) {
  // Remote clipboard files are downloaded into the config directory first;
  // only after the whole selection arrived does it become the OS clipboard
  // (CF_HDROP / text/uri-list). The files stay behind because the clipboard
  // references them, not because staging needs them.
  std::string stage_directory = platform::clipboard_cache_directory();
  if (stage_directory.empty()) {
    // No cache location (unusual, but a stripped-down service account may
    // have neither XDG_CACHE_HOME nor HOME): fall back to the config folder.
    const std::string config_dir = config_directory();
    if (!config_dir.empty()) {
      stage_directory =
          path_to_utf8(path_from_utf8(config_dir) / "clipboard-inbox");
    }
  }
  const auto staging = std::make_shared<clipboard_stage>(
      stage_directory,
      [clipboard = deps.clipboard](const std::vector<std::string>& paths) {
        if (!clipboard || !clipboard->available() ||
            !clipboard->set_files(paths)) {
          return false;
        }
        // These bytes came from the remote; the local file sync must not
        // offer them straight back.
        remember_clipboard_echoes(paths);
        return true;
      });

  // Virtual clipboard files: the viewer's OS clipboard names a read-only FUSE
  // mount instead of a downloaded copy. The page's loopback bridge relays each
  // range read to the host over its existing session. Without libfuse (or when
  // the mount fails) the page falls back to the download path.
  std::string virtual_directory = platform::clipboard_virtual_directory();
  if (virtual_directory.empty()) {
    virtual_directory =
        stage_directory.empty()
            ? std::string()
            : path_to_utf8(path_from_utf8(stage_directory) / "mount");
  }
  std::function<bool(const std::vector<std::string>&)> virtual_apply =
      [clipboard = deps.clipboard](const std::vector<std::string>& paths) {
        if (!clipboard || !clipboard->available() ||
            !clipboard->set_files(paths)) {
          return false;
        }
        // The mount paths must not travel back to the remote as a fresh copy.
        remember_clipboard_echoes(paths);
        return true;
      };
  std::function<void()> virtual_clear = [clipboard = deps.clipboard] {
    if (clipboard && clipboard->available()) clipboard->set_text({});
  };
  if (platform::clipboard_virtual_files_owned_by_backend()) {
    // The Windows publisher installs an OLE virtual-file data object itself
    // (see windows_virtual_clipboard.cpp). There are no real paths to hand to
    // CF_HDROP, and releasing the object is the mount's job, so applying and
    // clearing the path list must stay side-effect free.
    virtual_apply = [](const std::vector<std::string>&) { return true; };
    virtual_clear = [] {};
  }
  const auto virtual_clipboard_service = std::make_shared<virtual_clipboard>(
      virtual_directory,
      deps.clipboard != nullptr && deps.clipboard->available()
          ? platform_virtual_mount_factory()
          : virtual_mount_factory(),
      std::move(virtual_apply), std::move(virtual_clear),
      [&app](std::function<void()> fn) { app.post(std::move(fn)); });

  // ---- Remote access gate ---------------------------------------------
  // The listener is always on the wildcard (`::`, dual-stack) for hot
  // toggling; a connection accepted before the switch was turned off is still
  // rejected on every request.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    if (is_loopback_peer(req.peer_ip())) {
      next();
      return;
    }
    // A remote client is connected. This only marks its presence; the idle
    // timer still starts from /api/activity, so polling cannot keep a tab
    // unlocked forever.
    if (deps.lock) deps.lock->note_remote();
    const app_settings settings =
        deps.auth ? deps.auth->settings() : app_settings{};
    if (settings.allow_remote_access) {
      next();
      return;
    }
    uvcpp_json body;
    body["type"] = "error";
    body["code"] = "remote_access_disabled";
    body["message"] = "LAN access is disabled; enable it in Security";
    resp.status(403).json(body);
    resp.end();
  });

  // ---- IP allowlist ----------------------------------------------------
  // Applies to /api/* for non-loopback peers. The settings API has already
  // rejected malformed lists; a hand-edited one fails closed here. Loopback is
  // never filtered, so the local UI can always fix the list. The value is read
  // per request: a change affects the next request/connection and never drops
  // a session that is already established.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    if (is_loopback_peer(req.peer_ip()) ||
        req.path().compare(0, 5, "/api/") != 0) {
      next();
      return;
    }
    const app_settings settings =
        deps.auth ? deps.auth->settings() : app_settings{};
    if (allowlist_allows_text(settings.ip_allowlist, req.peer_ip())) {
      next();
      return;
    }
    uvcpp_json body;
    body["type"] = "error";
    body["code"] = "ip_not_allowed";
    body["message"] = "this address is not in the host's IP allowlist";
    resp.status(403).json(body);
    resp.end();
  });

  // ---- Loopback shell gate --------------------------------------------
  // A local browser is also "outside the shell". When allow_web_client is off,
  // the UI/state/login/device paths require the per-launch client token that
  // only the shell receives on its ready line. WebSocket upgrades are exempt
  // because browser WebSocket cannot send a custom header; they still require
  // a code or session token.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    if (!is_loopback_peer(req.peer_ip())) {
      next();
      return;
    }
    const app_settings settings =
        deps.auth ? deps.auth->settings() : app_settings{};
    if (settings.allow_web_client) {
      next();
      return;
    }
    const std::string& path = req.path();
    // Do not gate hashed assets: the browser fetches them without custom
    // headers. Gating the HTML entry point plus the state/login APIs is
    // enough; a browser cannot use the UI without the HTML and cannot obtain a
    // session token without the client token.
    // /api/transports is the capability advertisement peer cores fetch before
    // they open a data channel; gating it behind the shell token would make
    // core-to-core transport negotiation impossible. It exposes only ports
    // and availability, which /healthz already implies.
    // /api/device stays open on loopback so a shell can adopt a core started
    // by the service/helper; the handler itself rejects non-loopback peers and
    // non-loopback Host headers, so this does not undo the rebinding guard.
    const bool gated = path == "/" || path == "/index.html" ||
                       path == "/api/state" || path == "/api/login";
    const std::string* query_client = req.query("client");
    const bool token_ok =
        req.header("X-MoLink-Client") == deps.client_token ||
        (query_client != nullptr && *query_client == deps.client_token);
    if (!gated || token_ok) {
      next();
      return;
    }
    uvcpp_json body;
    body["type"] = "error";
    body["code"] = "client_token_required";
    body["message"] =
        "the web UI is only available through the desktop shell";
    resp.status(403).json(body);
    resp.end();
  });

  // ---- Remote browser gate --------------------------------------------
  // The desktop shell is loopback and always allowed. With allow_web_client
  // off, a non-loopback peer cannot load the UI, the login page, or the state
  // probe it needs; the remote-desktop WebSocket and authenticated APIs remain
  // available to moLink clients that know the code.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    if (is_loopback_peer(req.peer_ip())) {
      next();
      return;
    }
    const app_settings settings =
        deps.auth ? deps.auth->settings() : app_settings{};
    if (settings.allow_web_client && settings.allow_remote_access) {
      next();
      return;
    }
    const std::string& path = req.path();
    const bool websocket =
        req.header("Upgrade").find("websocket") != std::string::npos;
    const bool api = path.compare(0, 5, "/api/") == 0;
    const bool ui_or_login =
        path == "/healthz" ? false
                           : ((!api && !websocket) || path == "/api/state" ||
                              path == "/api/login");
    if (!ui_or_login) {
      next();
      return;
    }
    uvcpp_json body;
    body["type"] = "error";
    body["code"] = "web_client_disabled";
    body["message"] = "remote web access is disabled; enable it in Security";
    resp.status(403).json(body);
    resp.end();
  });

  // ---- CORS ------------------------------------------------------------
  app.use([](uvcpp_web_request& req, uvcpp_web_response& resp,
             uvcpp_web_next next) {
    const std::string origin = req.header("Origin");
    if (!origin.empty() && origin_allowed(origin)) {
      resp.set_header("Access-Control-Allow-Origin", origin);
      resp.set_header("Vary", "Origin");
      resp.set_header("Access-Control-Allow-Methods",
                      "GET, POST, PUT, DELETE, OPTIONS");
      resp.set_header("Access-Control-Allow-Headers",
                      "Authorization, Content-Type, X-MoLink-Token, "
                      "X-MoLink-Client");
      resp.set_header("Access-Control-Max-Age", "600");
    }
    resp.set_header("X-Content-Type-Options", "nosniff");
    if (req.method() == uvcpp::http_method::HTTP_OPTIONS) {
      resp.status(204).end();
      return;
    }
    next();
  });

  // ---- Idle lock -------------------------------------------------------
  // Only remote browsers lock. The local shell/browser is the person sitting
  // at the machine and stays usable; while a remote tab is locked, only the
  // state probe and the login/unlock endpoint remain reachable for it.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    if (!deps.lock || is_loopback_peer(req.peer_ip())) {
      next();
      return;
    }
    const std::string& path = req.path();
    const bool is_api = path.compare(0, 5, "/api/") == 0;
    const bool allowed = path == "/api/state" || path == "/api/login" ||
                         path == "/api/health" || path == "/api/transports";
    if (is_api && !allowed && deps.lock->locked()) {
      uvcpp_json body;
      body["type"] = "error";
      body["code"] = "locked";
      body["message"] = "the UI is locked; enter the verification code";
      resp.status(423).json(body);
      resp.end();
      return;
    }
    next();
  });

  // ---- Token guard for /api/* -----------------------------------------
  // /healthz and /api/health stay open: the shell's readiness probe and
  // monitoring need them, and they expose nothing beyond version and uptime.
  app.use([deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next next) {
    const std::string& path = req.path();
    const bool is_api = path.compare(0, 5, "/api/") == 0;
    // /api/device is loopback-only and self-checks the peer address.
    // /api/telegram/bind is the same: loopback peer plus loopback Host, and
    // its answer is the code the console already printed for that user.
    if (!is_api || path == "/api/health" || path == "/api/device" ||
        path == "/api/telegram/bind" ||
        path == "/api/state" || path == "/api/login" ||
        path == "/api/transports" || path == "/api/ui-preferences") {
      next();
      return;
    }
    // The bearer value is a session token issued by /api/login (or the local
    // shell's stable token). Verification codes are only accepted at login.
    if (deps.lock &&
        reject_throttled(resp, deps.lock->attempt_delay(req.peer_ip()))) {
      return;
    }
    const std::string supplied = bearer_token(req);
    if (deps.auth && deps.auth->valid_session(supplied)) {
      if (deps.lock) deps.lock->record_success(req.peer_ip());
      next();
      return;
    }
    if (!supplied.empty() && deps.lock &&
        reject_throttled(resp, deps.lock->record_failure(req.peer_ip()))) {
      return;
    }
    uvcpp_json body;
    body["type"] = "error";
    body["code"] = "unauthorized";
    body["message"] = "missing or invalid bearer token";
    resp.status(401).set_header("WWW-Authenticate", "Bearer").json(body);
    resp.end();
  });

  /// The clipboard note every endpoint reports: the startup reason when the
  /// backend never came up (or sync was switched off), otherwise what the
  /// backend reaches in this session type. /healthz, /api/state, /api/info and
  /// /api/stats all show this one string, so "clipboard is off" and "clipboard
  /// is off *because*" never come from different places.
  const auto clipboard_note = [deps]() -> std::string {
    if (!deps.clipboard_note.empty()) return deps.clipboard_note;
    if (const char* note = platform::clipboard_session_note(
            session_type_from_name(deps.session_type))) {
      return note;
    }
    return std::string();
  };

  /// Why input is where it is: the --no-input switch or the error that kept
  /// the backend from starting (deps.input_note), otherwise the backend's own
  /// reach note (a macOS host without the Accessibility grant). /healthz,
  /// /api/state, /api/device, /api/info and /api/stats all show this one
  /// string, so "input is off" and "input is off *because*" never come from
  /// different places.
  const auto input_note = [deps]() -> std::string {
    if (!deps.input_note.empty()) return deps.input_note;
    if (deps.input) {
      if (const char* note = deps.input->note(); note != nullptr) {
        return note;
      }
    }
    return std::string();
  };

  auto health = [deps, clipboard_note, input_note](uvcpp_web_request&,
                                                   uvcpp_web_response& resp,
                                                   uvcpp_web_next) {
    uvcpp_json j;
    j["status"] = "ok";
    j["service"] = MOLINK_CORE_SERVICE;
    j["version"] = MOLINK_VERSION;
    j["platform"] = molink::platform::name();
    // Same numbers hello_required states on the wire, so a monitor or the
    // directory can check compatibility without opening a session.
    j["protocol"] = protocol::kProtocolVersion;
    j["protocol_min"] = protocol::kProtocolMin;
    j["protocol_max"] = protocol::kProtocolMax;
    j["pid"] = current_pid();
    j["session_id"] = platform::process_session_id();
    j["uptime_ms"] = uptime_ms(deps.started_ms);
    j["sessions"] = deps.registry->size();
    // Which backend each platform service ended up with. The startup summary
    // prints the same names for a human, but this is the machine-readable
    // copy: one request per host answers "is this Windows box capturing with
    // DXGI, is that Wayland box down to XWayland, did the clipboard fall
    // back" without opening a session. A service that never came up reports
    // "none" instead of leaving the key out, so an old core is
    // distinguishable from a disabled one.
    uvcpp_json services;
    services["capture"] = deps.capture ? deps.capture->backend() : "none";
    // The backend name alone cannot say *why* capture is what it is: a macOS
    // host without the screen-recording grant and a host started with
    // --no-capture both answer "synthetic". The startup summary and the ready
    // line already carry the reason; a monitor should not have to read the
    // host's stderr to get it.
    if (!deps.capture_note.empty()) {
      services["capture_note"] = deps.capture_note;
    }
    services["input"] = deps.input ? deps.input->backend() : "none";
    services["clipboard"] = deps.clipboard
                                ? deps.clipboard->backend()
                                : (deps.clipboard_disabled ? "disabled"
                                                           : "none");
    // Reach or reason, not just the name: on Wayland "x11-selection" only
    // means what the compositor mirrors, and a backend that never came up has
    // its startup error here instead of only on the host's stderr.
    if (const std::string note = clipboard_note(); !note.empty()) {
      services["clipboard_note"] = note;
    }
    // Same idea for input: on macOS the backend name says nothing about
    // whether the Accessibility grant exists, and without it every event is
    // dropped before it reaches an application. "none" alone also cannot say
    // whether injection was switched off (--no-input) or never started.
    if (const std::string note = input_note(); !note.empty()) {
      services["input_note"] = note;
    }
    services["audio"] = deps.audio ? deps.audio->backend() : "none";
    // The backend name alone cannot say why audio is off (no sound server, no
    // monitor source, platform without loopback capture) or what format a
    // working backend negotiated. Same field the startup summary and ready
    // line print, so there is only one answer to keep in sync.
    if (!deps.audio_note.empty()) {
      services["audio_note"] = deps.audio_note;
    }
    j["services"] = std::move(services);
    resp.set_header("Cache-Control", "no-store").json(j);
    resp.end();
  };
  app.get("/healthz", health);
  app.get("/api/health", health);

/// The ID every surface shows. A prepared route captures this lambda once and
/// every handler reads the same live value from the same two inputs, so
/// /api/device, /api/state and the login reply can never disagree.
const auto device_public_id = [deps]() {
  return public_device_id(
      deps.device_id, deps.server ? deps.server->status() : server_status{});
};

app.get("/api/state",
          [deps, device_public_id, clipboard_note, input_note](
              uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
            uvcpp_json j;
            j["service"] = MOLINK_CORE_SERVICE;
            j["product"] = MOLINK_PRODUCT_NAME;
            j["version"] = MOLINK_VERSION;
            j["protocol"] = protocol::kProtocolVersion;
            j["protocol_min"] = protocol::kProtocolMin;
            j["protocol_max"] = protocol::kProtocolMax;
            j["device_id"] = device_public_id();
            const bool local = is_loopback_peer(req.peer_ip());
            j["local"] = local;
            const app_settings current_settings =
                deps.auth ? deps.auth->settings() : app_settings{};
            j["device_name"] = current_settings.device_name;
            j["allow_access_requests"] = current_settings.allow_access_requests;
            j["allow_remote_access"] = current_settings.allow_remote_access;
            j["host_only"] = current_settings.host_only;
            j["avatar"] = current_settings.avatar;
            j["platform"] = device_platform();
            j["session_type"] = deps.session_type;
            // The capture backend and the reason it is not the platform's real
            // grabber (synthetic on --no-capture, a missing screen-recording
            // grant, a display server that never came up), the same pair
            // /healthz reports as services.capture / services.capture_note.
            // The page polls this endpoint before any session exists, so the
            // screen chip can say what it grabs with (or why it cannot)
            // without opening one.
            {
              uvcpp_json capture;
              capture["available"] =
                  deps.capture != nullptr && deps.capture->is_real();
              capture["backend"] =
                  deps.capture ? deps.capture->backend() : std::string("none");
              if (!deps.capture_note.empty()) {
                capture["note"] = deps.capture_note;
              }
              j["capture"] = std::move(capture);
            }
            // The monitor layout in the same shape /api/stats carries, so the
            // home page and a monitor can read resolution and monitor count
            // before any session exists.
            if (deps.capture) {
              j["display"] = display_layout_json(deps.capture);
            }
            // The input injection backend, availability and reach-or-reason
            // note in the same shape /api/info, /api/stats and /healthz use:
            // backend is services.input ("none" on --no-input), available says
            // whether it can actually inject (a macOS host without the
            // Accessibility grant answers false), note is services.input_note.
            // The page polls this endpoint before any session exists, so the
            // input chip can name its backend (or say why it cannot inject)
            // without opening one.
            {
              uvcpp_json input;
              input["available"] =
                  deps.input != nullptr && deps.input->available();
              input["backend"] =
                  deps.input ? deps.input->backend() : std::string("none");
              if (const std::string note = input_note(); !note.empty()) {
                input["note"] = note;
              }
              j["input"] = std::move(input);
            }
            // Clipboard backend, availability and the reach-or-reason note in
            // the same shape /api/device, /api/info and /healthz use: backend
            // is services.clipboard ("disabled" on --no-clipboard, "none"
            // without a backend), note is services.clipboard_note (what it
            // reaches in this session, or why it never came up). Neither the
            // UI nor a bug report should have to infer that from the name or
            // the host's stderr.
            {
              uvcpp_json clipboard;
              clipboard["available"] =
                  deps.clipboard != nullptr && deps.clipboard->available();
              clipboard["backend"] =
                  deps.clipboard
                      ? deps.clipboard->backend()
                      : (deps.clipboard_disabled ? std::string("disabled")
                                                 : std::string("none"));
              if (const std::string note = clipboard_note(); !note.empty()) {
                clipboard["note"] = note;
              }
              j["clipboard"] = std::move(clipboard);
            }
            // The audio backend and its reason, same pair /healthz reports as
            // services.audio / services.audio_note. The page polls this
            // endpoint before any session exists, so it must be able to say
            // "loopback audio is off and why" without opening one.
            {
              uvcpp_json audio;
              audio["available"] =
                  deps.audio != nullptr && deps.audio->available();
              audio["backend"] =
                  deps.audio ? deps.audio->backend() : std::string("none");
              if (!deps.audio_note.empty()) {
                audio["note"] = deps.audio_note;
              }
              j["audio"] = std::move(audio);
            }
            {
              // Diagnostics writer health: how many lines were accepted,
              // dropped because the queue was full, still queued, and how
              // long the most recent disk batch took.
              const diag_log::stats log_stats = diag().metrics();
              uvcpp_json log_json;
              log_json["lines"] = log_stats.lines;
              log_json["dropped"] = log_stats.dropped;
              log_json["pending"] = log_stats.pending;
              log_json["flush_ms"] = log_stats.flush_ms;
              j["log"] = log_json;
            }
            if (deps.server) {
              const server_status status = deps.server->status();
              uvcpp_json server;
              server["url"] = effective_server_url(current_settings);
              server["custom_url"] = current_settings.server_url;
              server["default_url"] = default_server_url();
              server["enabled"] = current_settings.server_enabled;
              server["using_default"] =
                  current_settings.server_enabled &&
                  current_settings.server_url.empty();
              server["registered"] = status.registered;
              server["online"] = status.online;
              server["device_id"] = status.device_id;
              server["display_id"] = status.display_id;
              // The same value `/api/device` and the home page show, so a
              // client never has to guess which of the three to trust.
              server["public_id"] = device_public_id();
              server["domain"] = status.domain;
              server["domain_valid"] = status.domain_valid;
              server["last_error"] = status.last_error;
              server["last_error_at"] = status.last_error_at;
              server["consecutive_failures"] = status.consecutive_failures;
              j["server"] = server;
            }
            if (local && deps.access_requests) {
              j["access_requests"] = uvcpp_json::array();
              for (const access_request_info& request :
                   deps.access_requests->list()) {
                uvcpp_json item;
                item["id"] = request.id;
                item["peer_ip"] = request.peer_ip;
                item["name"] = request.name;
                item["client"] = request.client;
                item["created_ms"] = request.created_ms;
                j["access_requests"].push_back(std::move(item));
              }
            }
            // The local UI never reports the lock: it is exempt from the gate,
            // and a remote tab going idle must not show a lock screen here.
            j["locked"] =
                deps.lock != nullptr && deps.lock->locked() && !local;
            j["lock_timeout"] =
                deps.lock != nullptr ? deps.lock->timeout_seconds() : 0;
            j["open_sessions"] =
                deps.lock != nullptr ? deps.lock->open_sessions() : 0;
            const int configured_tcp =
                deps.network ? deps.network->tcp_port.load() : deps.config.port;
            const int configured_udp =
                deps.network ? deps.network->udp_port.load() : deps.config.udp_port;
            const int configured_h3 =
                deps.network ? deps.network->http3_port.load()
                             : deps.config.http3_port;
            const int configured_quic =
                deps.network ? deps.network->quic_port.load()
                             : deps.config.quic_port;
            const int configured_tcp_data =
                deps.network ? deps.network->tcp_data_port.load()
                             : deps.config.tcp_data_port;
            const int bound = effective_port(deps);
            j["host"] = deps.config.host;
            j["port"] = bound;
            j["bound_port"] = bound;
            j["tcp_port"] = configured_tcp;
            j["udp_port"] = configured_udp;
            j["http3_port"] = configured_h3;
            j["quic_port"] = configured_quic;
            j["tcp_data_port"] = configured_tcp_data;
            j["restart_required"] =
                configured_tcp != bound ||
                configured_udp != deps.config.udp_port ||
                configured_h3 != deps.config.http3_port ||
                configured_quic != deps.config.quic_port ||
                configured_tcp_data != deps.config.tcp_data_port;
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // Transport negotiation catalogue. The browser always has WebSocket; a
  // desktop peer can read this endpoint (or the matching `welcome` fields) and
  // pick the first transport it supports. Reserved entries are advertised with
  // available=false so clients do not try a port this build does not listen on.
  app.get("/api/transports",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            const int web_port = effective_port(deps);
            const auto port_of = [&deps](std::atomic<int> network_settings::*field,
                                         int fallback) {
              return deps.network ? (deps.network.get()->*field).load()
                                  : fallback;
            };
            const int http3_port =
                port_of(&network_settings::http3_port, deps.config.http3_port);
            const int quic_port =
                port_of(&network_settings::quic_port, deps.config.quic_port);
            const int tcp_data_port = port_of(
                &network_settings::tcp_data_port, deps.config.tcp_data_port);
            const int udp_port =
                port_of(&network_settings::udp_port, deps.config.udp_port);

            uvcpp_json j;
            j["current"] = "websocket";
            j["preferred"] = uvcpp_json::array();
            for (const char* name :
                 {"quic", "http3", "tcp", "http2", "websocket", "udp"}) {
              j["preferred"].push_back(name);
            }
            j["web"]["path"] = "/ws/session";
            // Public material for cert pinning on the data channels. The
            // fingerprint is checked by the client before the PEM becomes a
            // trusted CA; exposing a public certificate is harmless.
            if (!deps.cert_fingerprint.empty()) {
              j["tls_fingerprint"] = deps.cert_fingerprint;
            }
            if (!deps.tls_cert_pem.empty()) {
              j["tls_cert"] = deps.tls_cert_pem;
            }
            j["ports"]["web"] = web_port;
            j["ports"]["http3"] = http3_port;
            j["ports"]["quic"] = quic_port;
            j["ports"]["tcp_data"] = tcp_data_port;
            j["ports"]["udp_data"] = udp_port;
            j["transports"] = uvcpp_json::array();
            const auto add = [&j](const char* name, const char* role,
                                  bool available, bool secure, int port,
                                  const char* note) {
              uvcpp_json item;
              item["name"] = name;
              item["role"] = role;
              item["available"] = available;
              item["secure"] = secure;
              item["port"] = port;
              item["note"] = note;
              j["transports"].push_back(std::move(item));
            };
            add("websocket", "web", true, false, web_port,
                "browser baseline; /ws/session");
            add("http2", "data", deps.http2_available, false, web_port,
                "WebSocket over HTTP/2 (RFC 8441) on the web port");
            add("http3", "data",
                deps.http3_available && deps.http3_available->load(), true,
                http3_port, "WebSocket over HTTP/3 (RFC 9220)");
            // While remote access is off the listener stays on loopback, so
            // only a loopback caller can actually reach it.
            const bool quic_reachable =
                deps.quic_available && deps.quic_available->load() &&
                (is_loopback_peer(req.peer_ip()) ||
                 (deps.auth && deps.auth->settings().allow_remote_access));
            add("quic", "data", quic_reachable, true, quic_port,
                "MOLK session stream over QUIC");
            add("tcp", "data",
                deps.tcp_available && deps.tcp_available->load(), true,
                tcp_data_port, "MOLK session stream over TLS/TCP");
            add("udp", "data", false, false, udp_port,
                "direct data channel (planned)");
            // Advertise the host's own QUIC endpoint in the shape the
            // directory/relay ladder consumes. A listener that never came up
            // advertises nothing: a peer must not try a dead port. The host is
            // the address the caller used to reach us (Host header), falling
            // back to the configured bind address.
            std::string external_host = req.header("Host");
            if (!external_host.empty()) {
              const auto close = external_host.rfind(']');
              const auto colon = external_host.rfind(':');
              if (colon != std::string::npos &&
                  (close == std::string::npos || colon > close)) {
                external_host.resize(colon);
              }
            }
            if (external_host.empty()) external_host = deps.config.host;
            uvcpp_json endpoint_list = uvcpp_json::array();
            for (const server_client::relay_endpoint& endpoint :
                 advertised_quic_endpoints(
                     quic_reachable ? quic_port : 0, external_host)) {
              uvcpp_json item;
              item["protocol"] = endpoint.protocol;
              item["host"] = endpoint.host;
              item["port"] = endpoint.port;
              item["secure"] = endpoint.secure;
              endpoint_list.push_back(std::move(item));
            }
            j["endpoints"] = std::move(endpoint_list);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.post("/api/login",
           [deps, device_public_id](uvcpp_web_request& req,
                                    uvcpp_web_response& resp,
                                    uvcpp_web_next) {
             if (!deps.lock) {
               resp.status(503).json_str(R"({"error":"locking unavailable"})");
               resp.end();
               return;
             }
             const std::string peer = req.peer_ip();
             if (reject_throttled(resp, deps.lock->attempt_delay(peer))) return;
             // The second factor has its own failure budget; a locked TOTP
             // budget must also stop the request before the password check.
             if (reject_throttled(
                     resp, deps.lock->attempt_delay(peer, "totp"))) {
               return;
             }
             // The six-digit code travels in a header or a small JSON body.
             // (An old client sends neither, which is fine until 2FA is on.)
             std::string totp = req.header("X-MoLink-TOTP");
             if (totp.empty() && req.body_size() > 0) {
               try {
                 const uvcpp_json body =
                     uvcpp_json::parse(req.body_str());
                 if (body.is_object()) {
                   const auto it = body.find("totp");
                   if (it != body.end() && it->is_string()) {
                     totp = it->get<std::string>();
                   }
                 }
               } catch (...) {
                 // A malformed body is treated as "no second factor"; the
                 // normal missing/invalid replies below cover it.
               }
             }
             const login_result result =
                 deps.auth ? deps.auth->login(bearer_token(req), totp,
                                              /*consume=*/true)
                           : login_result{};
             if (result.totp_required) {
               uvcpp_json body;
               body["type"] = "error";
               body["code"] = "totp_required";
               body["message"] = "a six-digit two-factor code is required";
               resp.status(401).json(body);
               resp.end();
               return;
             }
             if (result.totp_invalid) {
               if (reject_throttled(
                       resp, deps.lock->record_failure(peer, "totp"))) {
                 return;
               }
               uvcpp_json body;
               body["type"] = "error";
               body["code"] = "invalid_totp";
               body["message"] = "the six-digit code is not valid";
               resp.status(401).json(body);
               resp.end();
               return;
             }
             if (!result.ok) {
               if (reject_throttled(resp, deps.lock->record_failure(peer))) {
                 return;
               }
               uvcpp_json body;
               body["type"] = "error";
               body["code"] = "invalid_token";
               body["message"] = "the verification code is not valid";
               resp.status(401).json(body);
               resp.end();
               return;
             }
             deps.lock->unlock();
             deps.lock->record_success(peer);
             deps.lock->record_success(peer, "totp");
             uvcpp_json j;
             j["ok"] = true;
             j["session_token"] = deps.auth->create_session();
             j["device_id"] = device_public_id();
             j["service"] = MOLINK_CORE_SERVICE;
             j["version"] = MOLINK_VERSION;
             j["protocol"] = 1;
             j["local"] = is_loopback_peer(req.peer_ip());
             j["lock_timeout"] = deps.lock->timeout_seconds();
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/activity",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (deps.lock) deps.lock->touch(!is_loopback_peer(req.peer_ip()));
             resp.status(204).end();
           });

  // Phase-2 directory configuration and status. Any authenticated session may
  // read it (the settings page shows the registration state); changing it
  // stays local-only below.
  auto server_json = [deps]() {
    const app_settings set = deps.auth ? deps.auth->settings() : app_settings{};
    const server_status status =
        deps.server ? deps.server->status() : server_status{};
    return server_status_json(set, status);
  };
  // The bind code is what turns a private chat into the alert destination, and
  // the same code later approves access requests from that chat. It is printed
  // to the local console, so it must not leave the machine: loopback peer plus
  // loopback Host, and never through /api/stats (which a remote session token
  // can read).
  app.get("/api/telegram/bind",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) ||
                !loopback_host_header(req)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            uvcpp_json body;
            const bool started = deps.telegram && deps.telegram->started();
            body["enabled"] = started;
            body["bound"] = deps.telegram && deps.telegram->bound();
            body["chat_id"] = deps.telegram ? deps.telegram->chat_id() : "";
            body["code"] = deps.telegram ? deps.telegram->bind_code() : "";
            body["access_requests"] =
                deps.telegram && deps.telegram->subscribes_access_requests();
            body["session_events"] =
                deps.telegram && deps.telegram->subscribes_session_events();
            body["alerts"] = deps.telegram && deps.telegram->subscribes_alerts();
            resp.set_header("Cache-Control", "no-store").json(body);
            resp.end();
          });
  app.get("/api/server",
          [deps, server_json](uvcpp_web_request& req, uvcpp_web_response& resp,
                              uvcpp_web_next) {
            if (!remote_ok(req, deps) || !deps.auth) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store").json(server_json());
            resp.end();
          });
  app.post("/api/server",
           [deps, server_json](uvcpp_web_request& req, uvcpp_web_response& resp,
                               uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const app_settings before = deps.auth->settings();
             const std::string* url = req.query("url");
             const std::string* invite = req.query("invite");
             const std::string* ca = req.query("ca");
             const std::string* enabled = req.query("enabled");
             bool server_enabled = before.server_enabled;
             if (enabled != nullptr) {
               server_enabled =
                   *enabled == "1" || *enabled == "true" || *enabled == "yes";
             }
             std::string error;
             if (!deps.auth->set_server(
                     url != nullptr ? *url : before.server_url,
                     invite != nullptr ? *invite : before.server_invite,
                     ca != nullptr ? *ca : before.server_ca, server_enabled,
                     error)) {
               uvcpp_json body;
               body["code"] = "invalid_server";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             if (deps.server) deps.server->reconfigure();
             resp.set_header("Cache-Control", "no-store").json(server_json());
             resp.end();
           });

  // Device lookups through this core's directory connection. The browser used
  // to call /v1/devices directly, which required it (not the core) to trust the
  // directory's CA; with a private/Origin certificate that failed and the UI
  // reported "could not reach the ID server" even though ICE sessions worked.
  auto directory_lookup = [deps](uvcpp_web_request& req,
                                 uvcpp_web_response& resp,
                                 const std::string& query) {
    (void)req;
    if (!deps.server) {
      resp.status(503).json_str(R"({"code":"directory_unavailable"})");
      resp.end();
      return;
    }
    std::string body;
    std::string error;
    int status = 0;
    if (!deps.server->directory_lookup(query, body, status, error)) {
      uvcpp_json j;
      j["type"] = "error";
      j["code"] = "directory_unreachable";
      j["message"] = error;
      resp.status(502).json(j);
      resp.end();
      return;
    }
    resp.set_header("Cache-Control", "no-store");
    if (status == 200) {
      resp.json_str(body);
    } else if (status == 404) {
      resp.status(404).json_str(
          R"({"type":"error","code":"unknown_device","message":"unknown device"})");
    } else if (status == 429) {
      resp.status(429).json_str(
          R"({"type":"error","code":"rate_limited","message":"the directory rate-limited this lookup"})");
    } else {
      uvcpp_json j;
      j["type"] = "error";
      j["code"] = "directory_error";
      j["message"] = body.empty() ? error : body;
      resp.status(502).json(j);
    }
    resp.end();
  };
  app.get("/api/directory/device",
          [directory_lookup](uvcpp_web_request& req, uvcpp_web_response& resp,
                             uvcpp_web_next) {
            const std::string* id = req.query("id");
            if (id == nullptr || id->empty()) {
              resp.status(400).json_str(R"({"code":"bad_request"})");
              resp.end();
              return;
            }
            directory_lookup(req, resp, "id=" + url_encode(*id));
          });
  app.get("/api/directory/devices",
          [directory_lookup](uvcpp_web_request& req, uvcpp_web_response& resp,
                             uvcpp_web_next) {
            const std::string* ids = req.query("ids");
            if (ids == nullptr || ids->empty()) {
              resp.status(400).json_str(R"({"code":"bad_request"})");
              resp.end();
              return;
            }
            directory_lookup(req, resp, "ids=" + url_encode(*ids));
          });

  // Chat between the person at this machine and a controlling client. The
  // local UI polls for new messages; the session websocket carries the other
  // side. Both use the same shared log.
  app.get("/api/chat",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.chat) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            uint64_t since = 0;
            if (const std::string* value = req.query("since")) {
              try {
                since = std::stoull(*value);
              } catch (...) {
                since = 0;
              }
            }
            uvcpp_json list = uvcpp_json::array();
            for (const chat_message& message : deps.chat->history(since)) {
              uvcpp_json item;
              item["id"] = message.id;
              item["from"] = message.from;
              item["sender_name"] = message.sender_name;
              item["sender_id"] = message.sender_id;
              item["sender_session"] = message.sender_session;
              item["text"] = message.text;
              item["ts"] = message.ts_ms;
              list.push_back(std::move(item));
            }
            uvcpp_json j;
            j["messages"] = std::move(list);
            j["cursor"] = deps.chat->cursor();
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.post("/api/chat",
           [deps, device_public_id](uvcpp_web_request& req,
                                    uvcpp_web_response& resp,
                                    uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.chat) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* value = req.query("text");
             const std::string text = value != nullptr ? *value : std::string();
             if (text.empty() || text.size() > 4096) {
               resp.status(400).json_str(
                   R"({"code":"bad_chat","message":"text must be 1..4096 bytes"})");
               resp.end();
               return;
             }
             const std::string host_name =
                 deps.auth ? deps.auth->settings().device_name : std::string();
             // The chat line identifies the host by the same id the UI shows,
             // not by a local identity the directory may never have seen.
             deps.chat->post(
                 "host", text, host_name,
                 device_public_id(), 0);
             resp.status(204).end();
           });

  // The local pane lists a folder the browser itself cannot read. Loopback
  // only: a page served by a remote core must never enumerate this machine's
  // filesystem. The page calls this only when /api/state reported
  // `local: true`, so the listing describes the browser's own machine.
  app.get("/api/fs/list",
          [](uvcpp_web_request& req, uvcpp_web_response& resp,
             uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip())) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const std::string home = platform::home_directory();
            const std::vector<fslist::root> roots =
                fslist::system_roots(home);
            uvcpp_json roots_json = fs_roots_json(roots);
            uvcpp_json entries = uvcpp_json::array();
            const bool want_roots = req.query("roots") != nullptr ||
                                    (req.query("path") != nullptr &&
                                     req.query("path")->empty());
            std::string path;
            std::string parent;
            if (want_roots) {
              // Volume list: every root is a directory row with an absolute
              // `path`, exactly like the remote channel's roots view.
              for (const fslist::root& root : roots) {
                uvcpp_json item = fs_root_json(root);
                item["dir"] = true;
                item["size"] = 0;
                item["mtime"] = 0;
                item["hidden"] = false;
                item["system"] = false;
                item["link"] = false;
                item["root"] = true;
                entries.push_back(std::move(item));
              }
            } else {
              const std::string* requested = req.query("path");
              const std::optional<fs::path> target =
                  local_absolute_path(requested != nullptr ? *requested : "");
              if (!target) {
                resp.status(400).json_str(
                    R"({"code":"bad_path","message":"invalid path"})");
                resp.end();
                return;
              }
              std::string why;
              const std::optional<fslist::listing> listed =
                  fslist::list_directory(fslist::native_path(*target), why);
              if (!listed) {
                uvcpp_json error;
                error["code"] = "bad_path";
                error["message"] = why;
                resp.status(400).json(error);
                resp.end();
                return;
              }
              path = listed->path;
              parent = listed->parent;
              for (const fslist::entry& entry : listed->entries) {
                entries.push_back(fs_entry_json(entry));
              }
            }
            uvcpp_json j;
            j["path"] = path;
            j["root"] = home;
            j["parent"] = parent;
            j["roots"] = std::move(roots_json);
            j["entries"] = std::move(entries);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // The local pane reads and writes files through these routes when the page
  // is served by the local core (the desktop shell). The browser's File System
  // Access API does not exist there, so without this "send from any folder"
  // and "receive into the current folder" cannot work. Loopback only, like
  // /api/fs/list: a remote page must never read or write this machine.
  app.get("/api/fs/read",
          [](uvcpp_web_request& req, uvcpp_web_response& resp,
             uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip())) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const std::string* requested = req.query("path");
            const std::optional<fs::path> target = local_absolute_path(
                requested != nullptr ? *requested : "");
            if (!target) {
              resp.status(400).json_str(R"({"code":"bad_path"})");
              resp.end();
              return;
            }
            std::error_code ec;
            const fs::path file = *target;
            if (!fs::is_regular_file(file, ec) || ec) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            const uint64_t size = fs::file_size(file, ec);
            if (ec) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            constexpr uint64_t kMaxReadBytes = 8ull * 1024ull * 1024ull;
            uint64_t offset = 0;
            uint64_t length = 0;
            const std::string* offset_query = req.query("offset");
            const std::string* length_query = req.query("length");
            if (offset_query != nullptr &&
                !parse_offset(*offset_query, offset)) {
              resp.status(400).json_str(R"({"code":"bad_offset"})");
              resp.end();
              return;
            }
            if (length_query == nullptr ||
                !parse_offset(*length_query, length) ||
                length > kMaxReadBytes) {
              resp.status(400).json_str(R"({"code":"bad_length"})");
              resp.end();
              return;
            }
            if (offset > size) {
              resp.status(416).json_str(
                  R"({"code":"offset_out_of_range"})");
              resp.end();
              return;
            }
            const uint64_t take = (std::min)(length, size - offset);
            std::ifstream in(file, std::ios::binary);
            if (!in) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            std::string data;
            if (take != 0) {
              in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
              if (!in) {
                resp.status(416).json_str(
                    R"({"code":"offset_out_of_range"})");
                resp.end();
                return;
              }
              data.resize(static_cast<std::size_t>(take));
              in.read(data.data(), static_cast<std::streamsize>(take));
              const std::streamsize got = in.gcount();
              data.resize(got > 0 ? static_cast<std::size_t>(got) : 0);
            }
            resp.set_header("Cache-Control", "no-store")
                .body(data, "application/octet-stream")
                .end();
          });

  app.post("/api/fs/write",
           [](uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* requested = req.query("path");
             const std::optional<fs::path> target = local_absolute_path(
                 requested != nullptr ? *requested : "");
             const std::string* offset_query = req.query("offset");
             uint64_t offset = 0;
             if (!target || offset_query == nullptr ||
                 !parse_offset(*offset_query, offset)) {
               resp.status(400).json_str(R"({"code":"bad_write"})");
               resp.end();
               return;
             }
             constexpr std::size_t kMaxWriteBytes = 8 * 1024 * 1024;
             if (req.body_size() > kMaxWriteBytes) {
               resp.status(413).json_str(R"({"code":"too_large"})");
               resp.end();
               return;
             }
             const std::string* truncate_query = req.query("truncate");
             const bool truncate =
                 truncate_query != nullptr && *truncate_query == "1";
             std::error_code ec;
             const fs::path file = *target;
             if (!file.parent_path().empty()) {
               fs::create_directories(file.parent_path(), ec);
               if (ec) {
                 resp.status(400).json_str(R"({"code":"bad_write"})");
                 resp.end();
                 return;
               }
             }
             std::fstream out;
             if (offset == 0 && truncate) {
               out.open(file, std::ios::binary | std::ios::out |
                                  std::ios::trunc);
             } else {
               out.open(file, std::ios::binary | std::ios::in |
                                  std::ios::out);
             }
             if (!out) {
               resp.status(404).json_str(R"({"code":"missing_file"})");
               resp.end();
               return;
             }
             out.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
             if (!out) {
               resp.status(416).json_str(
                   R"({"code":"offset_out_of_range"})");
               resp.end();
               return;
             }
             out.write(req.body_data(),
                       static_cast<std::streamsize>(req.body_size()));
             out.flush();
             if (!out) {
               resp.status(500).json_str(R"({"code":"write_failed"})");
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["received"] =
                 offset + static_cast<uint64_t>(req.body_size());
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/fs/move",
           [](uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"bad_move"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("from") ||
                 !body.contains("to") || !body["from"].is_string() ||
                 !body["to"].is_string()) {
               resp.status(400).json_str(R"({"code":"bad_move"})");
               resp.end();
               return;
             }
             const std::optional<fs::path> from =
                 local_absolute_path(body["from"].get<std::string>());
             const std::optional<fs::path> to =
                 local_absolute_path(body["to"].get<std::string>());
             if (!from || !to) {
               resp.status(400).json_str(R"({"code":"bad_move"})");
               resp.end();
               return;
             }
             std::error_code ec;
             if (!fs::is_regular_file(*from, ec) || ec) {
               resp.status(404).json_str(R"({"code":"missing_file"})");
               resp.end();
               return;
             }
             if (!to->parent_path().empty()) {
               fs::create_directories(to->parent_path(), ec);
               if (ec) {
                 resp.status(400).json_str(R"({"code":"bad_move"})");
                 resp.end();
                 return;
               }
             }
             const std::string final_path =
                 fslist::unique_destination(fslist::native_path(*to));
             fs::rename(*from, path_from_utf8(final_path), ec);
             if (ec) {
               resp.status(500).json_str(R"({"code":"move_failed"})");
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["path"] = final_path;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/fs/mkdir",
           [](uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"bad_mkdir"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("path") ||
                 !body["path"].is_string()) {
               resp.status(400).json_str(R"({"code":"bad_mkdir"})");
               resp.end();
               return;
             }
             const std::optional<fs::path> target =
                 local_absolute_path(body["path"].get<std::string>());
             if (!target) {
               resp.status(400).json_str(R"({"code":"bad_mkdir"})");
               resp.end();
               return;
             }
             std::error_code ec;
             fs::create_directories(*target, ec);
             if (ec || !fs::is_directory(*target, ec)) {
               resp.status(500).json_str(R"({"code":"mkdir_failed"})");
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["path"] = fslist::native_path(*target);
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/fs/remove",
           [](uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"bad_remove"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("path") ||
                 !body["path"].is_string()) {
               resp.status(400).json_str(R"({"code":"bad_remove"})");
               resp.end();
               return;
             }
             const std::optional<fs::path> target =
                 local_absolute_path(body["path"].get<std::string>());
             if (!target) {
               resp.status(400).json_str(R"({"code":"bad_remove"})");
               resp.end();
               return;
             }
             std::error_code ec;
             if (!fs::is_regular_file(*target, ec) || ec) {
               // Already gone is success: the caller is cleaning up a staged
               // download and only wants the file not to remain.
               uvcpp_json j;
               j["ok"] = true;
               resp.set_header("Cache-Control", "no-store").json(j);
               resp.end();
               return;
             }
             fs::remove(*target, ec);
             uvcpp_json j;
             j["ok"] = !ec;
             if (ec) j["message"] = "could not remove the file";
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  // The local shell watches its own clipboard for files. The page cannot
  // touch the OS clipboard's file list, so it polls this snapshot and then
  // uploads the contents to the remote session. Loopback only: a remote
  // browser must never receive the host machine's clipboard files.
  app.get("/api/clipboard-files",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.clipboard) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            refresh_clipboard_files(deps.clipboard);
            const auto snapshot = clipboard_snapshot();
            std::vector<clipboard_file> files;
            uint64_t version = 0;
            {
              std::lock_guard<std::mutex> lock(snapshot->mutex);
              files = snapshot->files;
              version = snapshot->version;
            }
            uvcpp_json list = uvcpp_json::array();
            for (const clipboard_file& file : files) {
              if (file.path.empty()) continue;
              uvcpp_json item;
              item["id"] = clipboard_file_id(file);
              item["name"] = file.name;
              item["size"] = file.size;
              if (file.is_dir) item["is_dir"] = true;
              if (!file.rel.empty() && file.rel != file.name) {
                item["rel"] = file.rel;
              }
              // True when this core just staged the file from the remote; the
              // page skips it so the two clipboard directions cannot ping-pong.
              item["echo"] = clipboard_echo_path(file.path);
              list.push_back(std::move(item));
            }
            uvcpp_json j;
            j["version"] = version;
            j["files"] = std::move(list);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.get("/api/clipboard-file",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.clipboard) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const std::string* id = req.query("id");
            if (id == nullptr || id->empty()) {
              resp.status(400).json_str(R"({"code":"bad_id"})");
              resp.end();
              return;
            }
            // Only serve a file that is currently on the clipboard; the id is
            // a hash so the path itself never reaches the page.
            std::string path;
            {
              const auto snapshot = clipboard_snapshot();
              std::lock_guard<std::mutex> lock(snapshot->mutex);
              for (const clipboard_file& file : snapshot->files) {
                if (clipboard_file_id(file) == *id) {
                  path = file.path;
                  break;
                }
              }
            }
            if (path.empty()) {
              resp.status(404).json_str(R"({"code":"not_on_clipboard"})");
              resp.end();
              return;
            }
            // Matches the page's per-batch limit. The old 64 MiB cap made
            // copying a video from Explorer fail with a silent 413.
            constexpr uint64_t kMaxClipboardFile =
                256ull * 1024ull * 1024ull;
            // One virtual-file fetch is 64 KiB; 8 MiB leaves room for a
            // caller that reads larger slices through the same route.
            constexpr uint64_t kMaxRangeBytes = 8ull * 1024ull * 1024ull;
            std::error_code ec;
            const std::filesystem::path fs_path = path_from_utf8(path);
            if (!std::filesystem::is_regular_file(fs_path, ec) || ec) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            const uint64_t size = std::filesystem::file_size(fs_path, ec);
            if (ec) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            // `offset` / `length` turn this into a range read for the virtual
            // clipboard stream. Without them the whole file is returned, as
            // before.
            uint64_t offset = 0;
            uint64_t length = 0;
            const std::string* offset_query = req.query("offset");
            const std::string* length_query = req.query("length");
            if (offset_query != nullptr &&
                !parse_offset(*offset_query, offset)) {
              resp.status(400).json_str(R"({"code":"bad_offset"})");
              resp.end();
              return;
            }
            if (length_query != nullptr) {
              if (!parse_offset(*length_query, length) ||
                  length > kMaxRangeBytes) {
                resp.status(400).json_str(R"({"code":"bad_length"})");
                resp.end();
                return;
              }
            }
            if (offset > size) {
              resp.status(416).json_str(
                  R"({"code":"offset_out_of_range"})");
              resp.end();
              return;
            }
            const uint64_t available = size - offset;
            const uint64_t take =
                // Parenthesised: the Windows headers still define a min macro.
                length_query != nullptr ? (std::min)(length, available)
                                        : available;
            // The whole-file form keeps the old 256 MiB ceiling. A bounded
            // range is already capped above, so it needs no second limit.
            if (length_query == nullptr && take > kMaxClipboardFile) {
              resp.status(413).json_str(R"({"code":"file_too_large"})");
              resp.end();
              return;
            }
            std::ifstream in(fs_path, std::ios::binary);
            if (!in) {
              resp.status(404).json_str(R"({"code":"missing_file"})");
              resp.end();
              return;
            }
            std::string data;
            if (take != 0) {
              in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
              if (!in) {
                resp.status(416).json_str(
                    R"({"code":"offset_out_of_range"})");
                resp.end();
                return;
              }
              data.resize(static_cast<std::size_t>(take));
              in.read(data.data(), static_cast<std::streamsize>(take));
              const std::streamsize got = in.gcount();
              data.resize(got > 0 ? static_cast<std::size_t>(got) : 0);
            }
            resp.set_header("Cache-Control", "no-store")
                .body(data, "application/octet-stream")
                .end();
          });

  // The local shell's picture clipboard. The page cannot read image/png from
  // the OS clipboard, so it polls this snapshot and uploads a new image to the
  // remote session through the ordinary file channel. Loopback only, like the
  // file list: a remote browser must never read this machine's clipboard.
  app.get("/api/clipboard-image-info",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.clipboard) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            refresh_clipboard_image(deps.clipboard);
            const auto snapshot = clipboard_image_state();
            uvcpp_json j;
            std::string hash;
            {
              std::lock_guard<std::mutex> lock(snapshot->mutex);
              j["version"] = snapshot->version;
              j["size"] = snapshot->png.size();
              j["too_large"] = snapshot->too_large;
              if (!snapshot->png.empty()) {
                hash = snapshot->hash;
                j["hash"] = hash;
              }
            }
            // True when this core just wrote the image while applying a
            // remote clipboard; the reverse sync must not offer it back.
            j["echo"] = clipboard_image_is_echo(hash);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.get("/api/clipboard-image",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.clipboard) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const auto snapshot = clipboard_image_state();
            std::vector<uint8_t> png;
            {
              std::lock_guard<std::mutex> lock(snapshot->mutex);
              png = snapshot->png;
            }
            if (png.empty()) {
              resp.status(404).json_str(R"({"code":"no_image"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store")
                .body(std::string(reinterpret_cast<const char*>(png.data()),
                                  png.size()),
                      "image/png")
                .end();
          });

  // ---- Remote clipboard files -> this machine's clipboard ---------------
  // Three loopback-only steps: declare a file, append its bytes in order, then
  // apply the completed set. A remote web page cannot use these routes; its
  // requests come from a non-loopback peer and are refused below.
  app.post("/api/clipboard-stage",
           [staging](uvcpp_web_request& req, uvcpp_web_response& resp,
                     uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("name") ||
                 !body["name"].is_string() || !body.contains("size") ||
                 !body["size"].is_number_integer()) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             uint64_t size = 0;
             try {
               size = body["size"].get<uint64_t>();
             } catch (...) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             std::string batch;
             if (body.contains("batch") && body["batch"].is_string()) {
               batch = body["batch"].get<std::string>();
             }
             std::string rel;
             if (body.contains("rel") && body["rel"].is_string()) {
               rel = body["rel"].get<std::string>();
             }
             bool is_dir = false;
             if (body.contains("is_dir") && body["is_dir"].is_boolean()) {
               is_dir = body["is_dir"].get<bool>();
             }
             bool replace = false;
             if (body.contains("replace") && body["replace"].is_boolean()) {
               replace = body["replace"].get<bool>();
             }
             std::string id;
             std::string path;
             const stage_error error =
                 staging->begin(body["name"].get<std::string>(), size, id,
                                path, batch, rel, is_dir, replace);
             if (error != stage_error::none) {
               send_stage_error(resp, error);
               return;
             }
             uvcpp_json out;
             out["id"] = id;
             out["path"] = path;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  app.post("/api/clipboard-stage/:id",
           [staging](uvcpp_web_request& req, uvcpp_web_response& resp,
                     uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* id = req.param("id");
             const std::string* offset_text = req.query("offset");
             uint64_t offset = 0;
             if (id == nullptr || id->empty() || offset_text == nullptr ||
                 !parse_offset(*offset_text, offset)) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_offset"})");
               resp.end();
               return;
             }
             uint64_t received = 0;
             const stage_error error =
                 staging->append(*id, offset, req.body_data(),
                                 req.body_size(), received);
             if (error != stage_error::none) {
               send_stage_error(resp, error);
               return;
             }
             uvcpp_json out;
             out["ok"] = true;
             out["received"] = received;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  // The viewer cancelled a download (clipboard changed, user pressed cancel):
  // delete its temp file now instead of waiting for the 30-minute sweep.
  app.del("/api/clipboard-stage/:id",
          [staging](uvcpp_web_request& req, uvcpp_web_response& resp,
                    uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip())) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const std::string* id = req.param("id");
            if (id == nullptr || id->empty()) {
              resp.status(400).json_str(R"({"code":"bad_stage_request"})");
              resp.end();
              return;
            }
            staging->abort(*id);
            uvcpp_json out;
            out["ok"] = true;
            resp.set_header("Cache-Control", "no-store").json(out);
            resp.end();
          });

  app.post("/api/clipboard-apply",
           [staging, clipboard = deps.clipboard](
               uvcpp_web_request& req, uvcpp_web_response& resp,
               uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("ids") ||
                 !body["ids"].is_array()) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             std::vector<std::string> ids;
             for (const auto& item : body["ids"]) {
               if (!item.is_string()) {
                 resp.status(400).json_str(
                     R"({"code":"bad_stage_request"})");
                 resp.end();
                 return;
               }
               ids.push_back(item.get<std::string>());
             }
             if (ids.empty() || ids.size() > 2000) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             std::size_t count = 0;
             const stage_error error = staging->apply(ids, count);
             if (error == stage_error::apply_failed &&
                 (!clipboard || !clipboard->available())) {
               resp.status(503).json_str(
                   R"({"code":"clipboard_unavailable"})");
               resp.end();
               return;
             }
             if (error != stage_error::none) {
               send_stage_error(resp, error);
               return;
             }
             uvcpp_json out;
             out["ok"] = true;
             out["count"] = count;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  // Remote clipboard image -> this machine's OS clipboard. The PNG was
  // downloaded into the staging folder like a file; here it becomes CF_DIB +
  // PNG / image/png / NSPasteboardTypePNG. `text` is included when the same
  // copy also carried text, so the native write publishes both formats.
  app.post("/api/clipboard-image-apply",
           [staging, clipboard = deps.clipboard](
               uvcpp_web_request& req, uvcpp_web_response& resp,
               uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!clipboard || !clipboard->available()) {
               resp.status(503).json_str(
                   R"({"code":"clipboard_unavailable"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("ids") ||
                 !body["ids"].is_array() || body["ids"].size() != 1 ||
                 !body["ids"][0].is_string()) {
               resp.status(400).json_str(
                   R"({"code":"bad_stage_request"})");
               resp.end();
               return;
             }
             std::string text;
             if (body.contains("text") && body["text"].is_string()) {
               text = body["text"].get<std::string>();
               if (text.size() > 192 * 1024) text.resize(192 * 1024);
             }
             std::string applied_hash;
             const std::string id = body["ids"][0].get<std::string>();
             const stage_error error = staging->apply_image(
                 id, [clipboard, &text, &applied_hash](
                         const std::vector<uint8_t>& bytes) {
                   if (bytes.empty()) return false;
                   applied_hash = clipboard_image_hash(bytes);
                   return clipboard->set_image(bytes, text);
                 });
             if (error != stage_error::none) {
               send_stage_error(resp, error);
               return;
             }
             // The reverse sync polls /api/clipboard-image; this mark stops it
             // from offering the image straight back to the remote.
             remember_clipboard_image_echo(applied_hash);
             uvcpp_json out;
             out["ok"] = true;
             out["count"] = 1;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  // ---- Virtual clipboard (FUSE) ---------------------------------------
  // The page forwards a `clipboard-sync.files` announcement here. The core
  // mounts the files read-only and puts the mount paths on the OS clipboard;
  // no file bytes move until the local user pastes.
  app.post("/api/clipboard-virtual-offer",
           [virtual_clipboard_service](uvcpp_web_request& req,
                                       uvcpp_web_response& resp,
                                       uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!virtual_clipboard_service ||
                 !virtual_clipboard_service->available()) {
               resp.status(503).json_str(
                   R"({"code":"clipboard_virtual_unavailable"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(
                   R"({"code":"bad_virtual_offer"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("files") ||
                 !body["files"].is_array()) {
               resp.status(400).json_str(
                   R"({"code":"bad_virtual_offer"})");
               resp.end();
               return;
             }
             std::vector<virtual_offer_request_file> files;
             for (const auto& item : body["files"]) {
               if (!item.is_object() || !item.contains("id") ||
                   !item["id"].is_number_integer() ||
                   !item.contains("name") || !item["name"].is_string() ||
                   !item.contains("size") ||
                   !item["size"].is_number_integer()) {
                 resp.status(400).json_str(
                     R"({"code":"bad_virtual_offer"})");
                 resp.end();
                 return;
               }
               virtual_offer_request_file file;
               try {
                 const int64_t id = item["id"].get<int64_t>();
                 const int64_t size = item["size"].get<int64_t>();
                 if (id <= 0 || id > 0x7fffffff || size < 0) {
                   resp.status(400).json_str(
                       R"({"code":"bad_virtual_offer"})");
                   resp.end();
                   return;
                 }
                 file.id = static_cast<uint32_t>(id);
                 file.size = static_cast<uint64_t>(size);
               } catch (...) {
                 resp.status(400).json_str(
                     R"({"code":"bad_virtual_offer"})");
                 resp.end();
                 return;
               }
               file.name = item["name"].get<std::string>();
               if (item.contains("rel") && item["rel"].is_string()) {
                 file.rel = item["rel"].get<std::string>();
               }
               if (item.contains("is_dir") && item["is_dir"].is_boolean()) {
                 file.is_dir = item["is_dir"].get<bool>();
               }
               if (file.is_dir && file.size != 0) {
                 resp.status(400).json_str(
                     R"({"code":"bad_virtual_offer"})");
                 resp.end();
                 return;
               }
               files.push_back(std::move(file));
               if (files.size() > 2000) break;
             }
             std::string session;
             if (body.contains("session") && body["session"].is_string()) {
               session = body["session"].get<std::string>();
             }
             std::size_t omitted = 0;
             std::string mount;
             std::vector<std::string> paths;
             std::string error;
             const virtual_offer_error result =
                 virtual_clipboard_service->offer(session, files, omitted,
                                                  mount, paths, error);
             if (result != virtual_offer_error::none) {
               uvcpp_json out;
               out["ok"] = false;
               out["code"] =
                   result == virtual_offer_error::unavailable
                       ? "clipboard_virtual_unavailable"
                       : result == virtual_offer_error::clipboard_unavailable
                             ? "clipboard_unavailable"
                             : result == virtual_offer_error::mount_failed
                                   ? "clipboard_virtual_mount_failed"
                                   : "bad_virtual_offer";
               out["message"] = error;
               const int status =
                   result == virtual_offer_error::bad_file
                       ? 400
                       : result == virtual_offer_error::mount_failed
                             ? 500
                             : 503;
               resp.status(status).json(out);
               resp.end();
               return;
             }
             uvcpp_json out;
             out["ok"] = true;
             out["mount"] = mount;
             out["omitted"] = omitted;
             out["paths"] = uvcpp_json::array();
             for (const std::string& path : paths) out["paths"].push_back(path);
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  app.post("/api/clipboard-virtual-clear",
           [virtual_clipboard_service](uvcpp_web_request& req,
                                       uvcpp_web_response& resp,
                                       uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             bool cleared = false;
             if (virtual_clipboard_service) {
               std::string mount;
               try {
                 const uvcpp_json body = uvcpp_json::parse(req.body_str());
                 if (body.is_object() && body.contains("mount") &&
                     body["mount"].is_string()) {
                   mount = body["mount"].get<std::string>();
                 }
               } catch (...) {
                 // An empty body clears unconditionally.
               }
               if (mount.empty()) {
                 virtual_clipboard_service->clear("page");
                 cleared = true;
               } else {
                 cleared = virtual_clipboard_service->clear_if(mount);
               }
             }
             uvcpp_json out;
             out["ok"] = true;
             out["cleared"] = cleared;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  // The page's relay for virtual-file reads. Text frames carry the core's
  // pull request, binary frames carry the host's 0x18 reply back.
  app.websocket(
      "/ws/clipboard-virtual",
      [virtual_clipboard_service](uvcpp::uvcpp_web_ws_request& ws) {
        uvcpp::uvcpp_ws_connection* conn = ws.connection();
        if (conn == nullptr) return;
        if (!is_loopback_peer(ws.request().peer_ip())) {
          conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                      "loopback only");
          return;
        }
        const std::string* mount = ws.query("mount");
        uint64_t bridge_id = 0;
        if (virtual_clipboard_service == nullptr || mount == nullptr ||
            mount->empty() ||
            !virtual_clipboard_service->bridge_attach(
                *mount,
                [conn](const std::string& message) {
                  conn->send_text(message.data(), message.size());
                },
                &bridge_id)) {
          conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                      "unknown mount");
          return;
        }
        const std::string generation = *mount;
        conn->on_binary([virtual_clipboard_service](const uint8_t* data,
                                                    size_t length) {
          virtual_clipboard_service->bridge_binary(data, length);
        });
        conn->on_close([virtual_clipboard_service, generation,
                        bridge_id](uvcpp::ws_close_code,
                                   const std::string&) {
          virtual_clipboard_service->bridge_detach(generation, bridge_id);
        });
      });

  // Voice call control for the person at this machine (the host UI polls).
  app.get("/api/call",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.call) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const call_snapshot state = deps.call->snapshot();
            uvcpp_json j;
            j["state"] = state.phase == call_phase::idle
                             ? "idle"
                             : (state.phase == call_phase::ringing ? "ringing"
                                                                   : "active");
            j["started_ms"] = state.started_ms;
            j["host_microphone"] = state.host_microphone;
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.post("/api/call",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.call) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* value = req.query("action");
             const std::string action =
                 value != nullptr ? *value : std::string();
             std::string err;
             bool ok = false;
             if (action == "accept") {
               ok = deps.call->accept(err);
             } else if (action == "decline") {
               ok = deps.call->decline();
             } else if (action == "end") {
               ok = deps.call->end();
             } else {
               resp.status(400).json_str(
                   R"({"code":"bad_call_action","message":"accept, decline or end"})");
               resp.end();
               return;
             }
             if (!ok) {
               uvcpp_json body;
               body["code"] = "call_failed";
               body["message"] = err;
               resp.status(409).json(body);
               resp.end();
               return;
             }
             resp.status(204).end();
           });

  app.post("/api/ui-state",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!deps.lock) {
               resp.status(204).end();
               return;
             }
             const std::string* sessions = req.query("sessions");
             const std::string* client = req.query("client");
             int count = 0;
             if (sessions != nullptr) {
               try {
                 count = std::stoi(*sessions);
               } catch (...) {
                 count = 0;
               }
             }
             deps.lock->set_ui_sessions(
                 client != nullptr ? *client : std::string(),
                 count < 0 ? 0 : (count > 64 ? 64 : count),
                 !is_loopback_peer(req.peer_ip()));
             resp.status(204).end();
           });

  app.post("/api/network",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!remote_ok(req, deps)) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!deps.network) {
               resp.status(503).json_str(R"({"error":"network settings unavailable"})");
               resp.end();
               return;
             }
             const std::string* tcp_value = req.query("tcp");
             const std::string* udp_value = req.query("udp");
             int tcp = 0;
             int udp = 0;
             try {
               tcp = tcp_value != nullptr ? std::stoi(*tcp_value) : -1;
               udp = udp_value != nullptr ? std::stoi(*udp_value) : -1;
             } catch (...) {
               tcp = -1;
               udp = -1;
             }
             if (tcp < 1 || tcp > 65535) {
               resp.status(400).json_str(
                   R"({"error":"tcp must be between 1 and 65535"})");
               resp.end();
               return;
             }
             if (udp < 1 || udp > 65535) {
               resp.status(400).json_str(
                   R"({"error":"udp must be between 1 and 65535"})");
               resp.end();
               return;
             }
             deps.network->tcp_port.store(tcp);
             deps.network->udp_port.store(udp);
             save_port_setting("tcp_port", tcp);
             save_port_setting("udp_port", udp);
             log_remote_setting_change(req, "network_ports");
             const int bound = effective_port(deps);
             uvcpp_json j;
             j["tcp_port"] = tcp;
             j["udp_port"] = udp;
             j["bound_port"] = bound;
             j["restart_required"] =
                 tcp != bound || udp != deps.config.udp_port;
             resp.json(j);
             resp.end();
           });

  app.post("/api/lock-timeout",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!deps.lock) {
               resp.status(503).json_str(R"({"error":"locking unavailable"})");
               resp.end();
               return;
             }
             const std::string* seconds = req.query("seconds");
             int value = -1;
             if (seconds != nullptr) {
               try {
                 value = std::stoi(*seconds);
               } catch (...) {
                 value = -1;
               }
             }
             if (value < 0 || value > 86400) {
               resp.status(400).json_str(
                   R"({"error":"seconds must be between 0 and 86400"})");
               resp.end();
               return;
             }
             deps.lock->set_timeout_seconds(value);
             save_lock_timeout_setting(value);
             uvcpp_json j;
             j["lock_timeout"] = value;
             resp.json(j);
             resp.end();
           });

  app.get("/api/device",
          [deps, virtual_clipboard_service, clipboard_note, input_note,
           device_public_id](uvcpp_web_request& req,
                             uvcpp_web_response& resp,
                             uvcpp_web_next) {
            // Loopback-only, and the local UI is exempt from the idle lock.
            // /api/device is exempt from the bearer-token middleware (a shell
            // adopts a core it did not spawn), so a remote session verifies
            // its token here instead. A remote caller never receives the
            // loopback token or client token, and there is no Host check on
            // this branch because the reader is not on the same machine.
            const std::string peer = req.peer_ip();
            const bool loopback = is_loopback_peer(peer);
            if (loopback) {
              if (!loopback_host_header(req)) {
                uvcpp_json body;
                body["type"] = "error";
                body["code"] = "loopback_only";
                body["message"] =
                    "device credentials are only served to loopback";
                resp.status(403).json(body);
                resp.end();
                return;
              }
            } else if (!deps.auth ||
                       !deps.auth->valid_session(bearer_token(req))) {
              uvcpp_json body;
              body["type"] = "error";
              body["code"] = "unauthorized";
              body["message"] = "a session token is required";
              resp.status(401).json(body);
              resp.end();
              return;
            }
            uvcpp_json j;
            j["device_id"] = device_public_id();
            j["service"] = MOLINK_CORE_SERVICE;
            j["product"] = MOLINK_PRODUCT_NAME;
            j["version"] = MOLINK_VERSION;
            j["protocol"] = protocol::kProtocolVersion;
            j["protocol_min"] = protocol::kProtocolMin;
            j["protocol_max"] = protocol::kProtocolMax;
            j["pid"] = current_pid();
    j["session_id"] = platform::process_session_id();
            j["tls"] = deps.tls_enabled;
            // Device credentials are loopback-only: `deps.auth->local_session_token()`
            // authenticates every request on this core, so handing it (or
            // `deps.client_token`, which bypasses the shell gate) to a remote
            // page would let that page adopt the local identity.
            j["token"] = loopback && deps.auth
                             ? deps.auth->local_session_token()
                             : std::string();
            // The desktop shell needs this to build the UI URL when it adopts
            // a core that another process (the service or helper) started.
            // The peer and Host checks above confine it to the local machine.
            j["client_token"] = loopback ? deps.client_token : std::string();
            const code_view code =
                deps.auth ? deps.auth->view() : code_view{};
            if (deps.auth) deps.auth->refresh_daily();
            const app_settings current_settings =
                deps.auth ? deps.auth->settings() : app_settings{};
            j["device_name"] = current_settings.device_name;
            j["avatar"] = current_settings.avatar;
            j["network"]["ipv6_enabled"] =
                current_settings.net_ipv6_enabled;
            j["network"]["family_preference"] =
                current_settings.net_family_preference;
            j["platform"] = device_platform();
            j["addresses"] = uvcpp_json::array();
            for (const std::string& address : platform::local_ipv4_addresses()) {
              j["addresses"].push_back(address);
            }
            // IPv6 literal: the client brackets it when a port is appended.
            // With IPv6 turned off, do not advertise a family we refuse to use.
            if (current_settings.net_ipv6_enabled &&
                !net::env_flag_off("MOLINK_NET_IPV6")) {
              for (const std::string& address :
                   platform::local_ipv6_addresses()) {
                j["addresses"].push_back(address);
              }
            }
            j["code"]["mode"] = code.mode;
            j["code"]["value"] = code.value;
            j["code"]["remaining"] = code.remaining;
            j["code"]["uses"] = code.uses;
            j["code"]["long_term_set"] = code.long_term_set;
            j["code"]["single_enabled"] = code.single_enabled;
            j["code"]["multi_enabled"] = code.multi_enabled;
            j["host"] = deps.config.host;
            j["port"] = effective_port(deps);
            j["capabilities"]["screen_capture"] =
                deps.capture != nullptr && deps.capture->is_real();
            j["capabilities"]["input_injection"] =
                deps.input != nullptr && deps.input->available();
            j["capabilities"]["clipboard"] =
                deps.clipboard != nullptr && deps.clipboard->available();
            // The viewer can mount remote clipboard files and pull ranges on
            // paste instead of downloading the whole selection on copy.
            j["capabilities"]["clipboard_virtual"] =
                virtual_clipboard_service != nullptr &&
                virtual_clipboard_service->available();
            // Loopback audio the host can stream to a viewer, the same answer
            // /api/state and /api/info give as `audio.available`.
            j["capabilities"]["audio"] =
                deps.audio != nullptr && deps.audio->available();
            // The audio object in the same shape /api/state and /api/info
            // carry: backend name and the reason/format note /healthz reports,
            // so the home page can name the loopback backend (or explain the
            // missing audio) before any session exists.
            {
              uvcpp_json audio;
              audio["available"] =
                  deps.audio != nullptr && deps.audio->available();
              audio["backend"] =
                  deps.audio ? deps.audio->backend() : std::string("none");
              if (!deps.audio_note.empty()) {
                audio["note"] = deps.audio_note;
              }
              j["audio"] = std::move(audio);
            }
            // The capture object in the same shape /api/state and /api/info
            // carry: whether the host runs its platform's real grabber,
            // backend name (/healthz's services.capture: "synthetic" when
            // capture was switched off or the grant is missing) and the
            // why-not note, so the home page's screen chip can name the backend
            // before any session exists.
            {
              uvcpp_json capture;
              capture["available"] =
                  deps.capture != nullptr && deps.capture->is_real();
              capture["backend"] =
                  deps.capture ? deps.capture->backend() : std::string("none");
              if (!deps.capture_note.empty()) {
                capture["note"] = deps.capture_note;
              }
              j["capture"] = std::move(capture);
            }
            // The monitor layout in the same shape /api/stats and /api/state
            // carry, so the home page can show resolution and monitor count
            // before any session exists.
            if (deps.capture) {
              j["display"] = display_layout_json(deps.capture);
            }
            // The input injection backend in the same shape /api/state and
            // /api/info carry: backend name (/healthz's services.input, "none"
            // on --no-input), whether it can reach the desktop, and the note
            // /healthz reports as input_note, so the home page's input chip
            // can name the backend before any session exists.
            {
              uvcpp_json input;
              input["available"] =
                  deps.input != nullptr && deps.input->available();
              input["backend"] =
                  deps.input ? deps.input->backend() : std::string("none");
              if (const std::string note = input_note(); !note.empty()) {
                input["note"] = note;
              }
              j["input"] = std::move(input);
            }
            // The clipboard object in the same shape /api/state and /api/info
            // carry: backend name (/healthz's services.clipboard, so "disabled"
            // on --no-clipboard and "none" without a backend) and the
            // reach-or-reason note, so the home page's clipboard chip can say
            // what the host's clipboard reaches (or why it is off) before any
            // session exists.
            {
              uvcpp_json clipboard;
              clipboard["available"] =
                  deps.clipboard != nullptr && deps.clipboard->available();
              clipboard["backend"] =
                  deps.clipboard
                      ? deps.clipboard->backend()
                      : (deps.clipboard_disabled ? std::string("disabled")
                                                 : std::string("none"));
              if (const std::string note = clipboard_note(); !note.empty()) {
                clipboard["note"] = note;
              }
              j["clipboard"] = std::move(clipboard);
            }
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.get("/api/discovery",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            uvcpp_json devices = uvcpp_json::array();
            if (deps.discovery) {
              for (const discovered_peer& peer : deps.discovery->peers()) {
                uvcpp_json item;
                item["device_id"] = peer.device_id;
                item["name"] = peer.name;
                item["platform"] = peer.platform;
                item["host"] = peer.host;
                item["port"] = peer.port;
                // Which beacon carried the address, so the page can tell an
                // IPv4 LAN peer from one reached over IPv6.
                item["family"] = peer.family;
                item["last_seen_ms"] = peer.last_seen_ms;
                devices.push_back(std::move(item));
              }
            }
            const app_settings settings =
                deps.auth ? deps.auth->settings() : app_settings{};
            uvcpp_json j;
            j["enabled"] = settings.allow_remote_access &&
                           settings.discovery_enabled;
            j["devices"] = std::move(devices);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // Security settings and code management. The settings page is readable and
  // writable from an authenticated remote session; the verification-code and
  // directory-registration routes below stay local-only.
  auto access_decision = [deps](uvcpp_web_request& req,
                                uvcpp_web_response& resp, bool allow) {
    if (!remote_ok(req, deps)) {
      resp.status(403).json_str(R"({"code":"loopback_only"})");
      resp.end();
      return;
    }
    const std::string* raw = req.query("id");
    const uint32_t id = raw != nullptr
                            ? static_cast<uint32_t>(
                                  std::strtoul(raw->c_str(), nullptr, 10))
                            : 0;
    // Approving can narrow this one connection: "view_only" or "assist".
    // An empty/absent policy keeps the host-wide default.
    const std::string* requested_policy = req.query("policy");
    const std::string policy =
        requested_policy != nullptr ? *requested_policy : std::string();
    if (!policy.empty() && !valid_access_policy(policy)) {
      resp.status(400).json_str(R"({"code":"invalid_access_policy"})");
      resp.end();
      return;
    }
    const bool ok =
        deps.access_requests != nullptr &&
        (allow ? deps.access_requests->approve(id, policy)
               : deps.access_requests->deny(id));
    if (ok) {
      log_remote_setting_change(req,
                                allow ? "access.approve" : "access.deny");
    }
    uvcpp_json j;
    j["ok"] = ok;
    resp.status(ok ? 200 : 404).json(j);
    resp.end();
  };

  app.post("/api/access/approve",
           [access_decision](uvcpp_web_request& req, uvcpp_web_response& resp,
                             uvcpp_web_next) {
             access_decision(req, resp, true);
           });
  app.post("/api/access/deny",
           [access_decision](uvcpp_web_request& req, uvcpp_web_response& resp,
                             uvcpp_web_next) {
             access_decision(req, resp, false);
           });

  app.get("/api/windows/sessions",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store")
                .json_str(platform::session_command("sessions"));
            resp.end();
          });

  auto windows_session_action = [deps](uvcpp_web_request& req,
                                       uvcpp_web_response& resp,
                                       const char* action) {
    if (!remote_ok(req, deps)) {
      resp.status(403).json_str(R"({"code":"loopback_only"})");
      resp.end();
      return;
    }
    const std::string* raw = req.query("id");
    const std::string id = raw != nullptr ? *raw : std::string();
    if (id.empty() || id.find_first_not_of("0123456789") != std::string::npos) {
      resp.status(400).json_str(R"({"ok":false,"error":"bad_session_id"})");
      resp.end();
      return;
    }
    if (!is_loopback_peer(req.peer_ip())) {
      log_remote_setting_change(req, std::string("windows.session.") + action);
    }
    resp.set_header("Cache-Control", "no-store")
        .json_str(platform::session_command(std::string(action) + " " + id));
    resp.end();
  };
  app.post("/api/windows/session/switch",
           [windows_session_action](uvcpp_web_request& req,
                                    uvcpp_web_response& resp,
                                    uvcpp_web_next) {
             windows_session_action(req, resp, "switch");
           });
  app.post("/api/windows/session/kick",
           [windows_session_action](uvcpp_web_request& req,
                                    uvcpp_web_response& resp,
                                    uvcpp_web_next) {
             windows_session_action(req, resp, "kick");
           });

  app.get("/api/service/status",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const service_status_info status = query_session_service();
            uvcpp_json j;
            j["available"] = status.available;
            j["installed"] = status.installed;
            j["running"] = status.running;
            j["desired"] =
                deps.auth ? deps.auth->settings().service_desired_running
                          : true;
            j["platform"] = status.platform;
            j["autostart"] = status.autostart;
            // Windows-only diagnostics: what the service is registered with,
            // what this build expects, and whether the core can re-register
            // without another UAC prompt. Linux has no ImagePath to compare.
            if (status.platform == "windows") {
              j["path"] = status.registered_path;
              j["expected"] = status.expected_path;
              j["stale"] = status.stale;
              j["elevated"] = status.elevated;
            }
            if (!status.error.empty()) j["error"] = status.error;
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // Installing, stopping or uninstalling the service changes how the host
  // starts up, so those actions stay local-only even for an authenticated
  // remote session. The status above is readable remotely.
  auto service_action = [deps](uvcpp_web_request& req,
                               uvcpp_web_response& resp,
                               const char* action) {
    if (!is_loopback_peer(req.peer_ip())) {
      resp.status(403).json_str(R"({"code":"loopback_only"})");
      resp.end();
      return;
    }
    std::string err;
    bool ok = false;
    const std::string what(action);
    if (what == "install") {
      ok = install_session_service(err);
    } else if (what == "uninstall") {
      ok = uninstall_session_service(err);
    } else if (what == "start") {
      ok = start_session_service(err);
    } else if (what == "stop") {
      ok = stop_session_service(err);
    } else if (what == "restart") {
      ok = restart_session_service(err);
    }
    if (what == "start" || what == "install" || what == "restart") {
      if (deps.auth) deps.auth->set_service_desired_running(true);
    } else if (what == "stop" || what == "uninstall") {
      if (deps.auth) deps.auth->set_service_desired_running(false);
    }
    uvcpp_json j;
    j["ok"] = ok;
    if (!err.empty()) j["error"] = err;
    resp.status(ok ? 200 : 500).json(j);
    resp.end();
  };
  app.post("/api/service/install",
           [service_action](uvcpp_web_request& req, uvcpp_web_response& resp,
                            uvcpp_web_next) {
             service_action(req, resp, "install");
           });
  app.post("/api/service/uninstall",
           [service_action](uvcpp_web_request& req, uvcpp_web_response& resp,
                            uvcpp_web_next) {
             service_action(req, resp, "uninstall");
           });
  app.post("/api/service/start",
           [service_action](uvcpp_web_request& req, uvcpp_web_response& resp,
                            uvcpp_web_next) {
             service_action(req, resp, "start");
           });
  app.post("/api/service/stop",
           [service_action](uvcpp_web_request& req, uvcpp_web_response& resp,
                            uvcpp_web_next) {
             service_action(req, resp, "stop");
           });
  app.post("/api/service/restart",
           [service_action](uvcpp_web_request& req, uvcpp_web_response& resp,
                            uvcpp_web_next) {
             service_action(req, resp, "restart");
           });

  // ---- Self-update -----------------------------------------------------
  // check/apply return immediately with the current state; the actual work
  // happens on the update worker, so a slow GitHub request never blocks the
  // capture/input loop. The page polls /api/update/state (and may listen on
  // /ws/update).
  auto update_json = [](const update_snapshot& state) {
    uvcpp_json j;
    j["phase"] = update_phase_name(state.phase);
    j["current"] = state.current;
    j["latest"] = state.latest;
    j["update_available"] = state.update_available;
    j["asset_index"] = state.asset_index;
    j["bytes"] = static_cast<long long>(state.bytes);
    j["total_bytes"] = static_cast<long long>(state.total_bytes);
    j["progress"] = state.progress;
    j["form"] = state.form;
    j["error_code"] = state.error_code;
    j["message"] = state.message;
    j["exit_code"] = state.exit_code;
    if (state.asset_index >= 0 && !state.asset.name.empty()) {
      uvcpp_json asset;
      asset["name"] = state.asset.name;
      asset["url"] = state.asset.url;
      asset["size"] = static_cast<long long>(state.asset.size);
      asset["sha256"] = state.asset.digest;
      j["asset"] = std::move(asset);
    } else {
      j["asset"] = nullptr;
    }
    return j;
  };

  app.get("/api/update/state",
          [deps, update_json](uvcpp_web_request&, uvcpp_web_response& resp,
                              uvcpp_web_next) {
            if (!deps.updater) {
              resp.status(503).json_str(R"({"code":"update_unavailable"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store")
                .json(update_json(deps.updater->snapshot()));
            resp.end();
          });

  app.get("/api/update/check",
          [deps, update_json](uvcpp_web_request&, uvcpp_web_response& resp,
                              uvcpp_web_next) {
            if (!deps.updater) {
              resp.status(503).json_str(R"({"code":"update_unavailable"})");
              resp.end();
              return;
            }
            deps.updater->start_check();
            resp.status(202)
                .set_header("Cache-Control", "no-store")
                .json(update_json(deps.updater->snapshot()));
            resp.end();
          });

  app.post("/api/update/apply",
           [deps, update_json](uvcpp_web_request& req,
                               uvcpp_web_response& resp,
                               uvcpp_web_next) {
             if (!deps.updater) {
               resp.status(503).json_str(R"({"code":"update_unavailable"})");
               resp.end();
               return;
             }
             int asset_index = -1;
             bool restart = true;
             if (req.body_size() > 0) {
               try {
                 const uvcpp_json body = uvcpp_json::parse(req.body_str());
                 if (body.is_object()) {
                   if (body.contains("asset") && body["asset"].is_number_integer()) {
                     asset_index = body["asset"].get<int>();
                   }
                   if (body.contains("restart") && body["restart"].is_boolean()) {
                     restart = body["restart"].get<bool>();
                   }
                 }
               } catch (...) {
                 resp.status(400).json_str(R"({"code":"invalid_body"})");
                 resp.end();
                 return;
               }
             }
             if (asset_index < -1) {
               resp.status(400).json_str(R"({"code":"invalid_asset"})");
               resp.end();
               return;
             }
             if (deps.updater->busy()) {
               resp.status(409)
                   .json(update_json(deps.updater->snapshot()));
               resp.end();
               return;
             }
             deps.updater->start_apply(asset_index, restart);
             resp.status(202)
                 .set_header("Cache-Control", "no-store")
                 .json(update_json(deps.updater->snapshot()));
             resp.end();
           });

  // State changes for an open page. Subscribe while the socket is alive and
  // post every send back to the app loop: the worker must not touch a
  // connection the loop owns.
  app.websocket(
      "/ws/update",
      [&app, deps, update_json](uvcpp::uvcpp_web_ws_request& ws) {
        if (!deps.updater) return;
        uvcpp::uvcpp_ws_connection* conn = ws.connection();
        if (conn == nullptr) return;
        // A browser WebSocket cannot send an Authorization header, so the
        // session token travels in the query (the same arrangement as the
        // relay sockets). Never stream update state to an unauthenticated
        // peer, even on loopback.
        const std::string* token = ws.query("token");
        if (token == nullptr || token->empty() || !deps.auth ||
            !deps.auth->valid_session(*token)) {
          conn->close(uvcpp::ws_close_code::POLICY_VIOLATION,
                      "missing or invalid token");
          return;
        }
        auto alive = std::make_shared<std::atomic<bool>>(true);
        auto send_state = [alive, conn, update_json](
                              const update_snapshot& state) {
          if (!alive->load()) return;
          uvcpp_json j = update_json(state);
          j["type"] = "update";
          const std::string text = uvcpp::uvcpp_json_dump(j);
          conn->send_text(text.data(), text.size());
        };
        const int id = deps.updater->subscribe(
            [&app, alive, send_state](const update_snapshot& state) {
              app.post([alive, send_state, state] {
                if (!alive->load()) return;
                send_state(state);
              });
            });
        conn->on_close([deps, alive, id](uvcpp::ws_close_code,
                                         const std::string&) {
          alive->store(false);
          deps.updater->unsubscribe(id);
        });
        // The current state once the upgrade has completed, so a page that
        // opens the socket late does not wait for the next transition.
        const update_snapshot initial = deps.updater->snapshot();
        app.post([alive, send_state, initial] {
          if (!alive->load()) return;
          send_state(initial);
        });
      });

  // ---- AV1 encoder settings -------------------------------------------
  // Host-only: the encoder lives on the machine producing the picture. The
  // active quality preset still supplies the defaults, so "auto" keeps the
  // adaptive behaviour and the explicit values only override it.
  auto encoding_json = [deps]() {
    uvcpp_json j;
    const app_settings settings =
        deps.auth ? deps.auth->settings() : app_settings{};
    j["available"] = av1_encode_available();
    j["enabled"] = settings.av1_enabled;
    j["full_frame"] = settings.av1_full_frame;
    j["device"] = settings.av1_device;
    j["speed"] = settings.av1_speed;
    j["qp"] = settings.av1_qp;
    j["max_area_percent"] = settings.av1_max_area_percent;
    j["threads"] = settings.av1_threads;
    j["keyframe_interval_seconds"] = settings.keyframe_interval_seconds;
    j["codec_preference"] = settings.stream_codec;
    j["video_mode"] = settings.video_mode;
    j["stream_enter_percent"] = settings.stream_enter_percent;
    j["devices"] = uvcpp_json::array();
    for (const av1_encoder_device& device : av1_encoder_devices()) {
      uvcpp_json item;
      item["id"] = device.id;
      item["name"] = device.name;
      item["hardware"] = device.hardware;
      item["available"] = device.available;
      if (!device.detail.empty()) item["detail"] = device.detail;
      j["devices"].push_back(std::move(item));
    }
    // Capability query only: which encoders this host can run and the
    // resolution it is capturing. The session's picture tier comes from the
    // viewer ('session-preset'), never from this endpoint.
    j["encoders"] = uvcpp_json::array();
    for (const video_encoder_backend& backend : video_encoder_backends()) {
      uvcpp_json item;
      item["id"] = backend.id;
      item["name"] = backend.name;
      item["hardware"] = backend.hardware;
      item["available"] = backend.available;
      item["av1"] = backend.av1_stream;
      item["h264"] = backend.h264_stream;
      item["vp9"] = backend.vp9_stream;
      item["vp8"] = backend.vp8_stream;
      j["encoders"].push_back(std::move(item));
    }
    if (deps.capture) {
      const display_info display = deps.capture->current_display_info();
      j["max_width"] = display.width;
      j["max_height"] = display.height;
      j["display_scale"] = display.scale;
    }
    if (deps.capture) {
      const quality_mode mode = deps.capture->quality();
      const quality_profile profile = quality_profile_for(mode);
      j["active_quality"] = quality_mode_name(mode);
      uvcpp_json effective;
      effective["speed"] = settings.av1_speed;
      bool hardware = false;
      for (const av1_encoder_device& device : av1_encoder_devices()) {
        if (!device.hardware || !device.available) continue;
        if (settings.av1_device == "auto" ||
            settings.av1_device == device.id) {
          hardware = true;
          break;
        }
      }
      effective["hardware"] = hardware;
      int enc_mode =
          av1_enc_mode_for(settings.av1_speed, settings.av1_threads);
      if (hardware) {
#if MOLINK_HAVE_NVENC
        enc_mode = nvenc_preset_for(settings.av1_speed);
#else
        enc_mode = 0;
#endif
      }
      effective["enc_mode"] = enc_mode;
      effective["threads"] =
          hardware ? 0 : av1_threads_for(settings.av1_threads);
      effective["qp"] = settings.av1_qp >= 1 && settings.av1_qp <= 63
                            ? settings.av1_qp
                            : profile.av1_qp;
      // Full-frame AV1 must cover every changed rectangle, so the area cap
      // does not apply there.
      effective["max_area_percent"] =
          settings.av1_full_frame
              ? 100
              : (settings.av1_max_area_percent >= 1 &&
                         settings.av1_max_area_percent <= 100
                     ? settings.av1_max_area_percent
                     : profile.av1_max_area_percent);
      j["effective"] = effective;
    }
    return j;
  };
  app.get("/api/encoding",
          [deps, encoding_json](uvcpp_web_request& req, uvcpp_web_response& resp,
                          uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store").json(encoding_json());
            resp.end();
          });
  app.post("/api/encoding",
           [deps, encoding_json](uvcpp_web_request& req,
                                 uvcpp_web_response& resp,
                                 uvcpp_web_next) {
             if (!remote_ok(req, deps)) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!deps.auth) {
               resp.status(503).json_str(
                   R"({"code":"settings_unavailable"})");
               resp.end();
               return;
             }
             const app_settings before = deps.auth->settings();
             auto query_bool = [&req](const char* name, bool fallback) {
               const std::string* value = req.query(name);
               if (value == nullptr) return fallback;
               return *value == "1" || *value == "true" ||
                      *value == "yes";
             };
             auto query_int = [&req](const char* name, int fallback) {
               const std::string* value = req.query(name);
               if (value == nullptr) return fallback;
               try {
                 return std::stoi(*value);
               } catch (...) {
                 return fallback;
               }
             };
             const bool enabled = query_bool("enabled", before.av1_enabled);
             const bool full_frame =
                 query_bool("full_frame", before.av1_full_frame);
             const std::string* device_value = req.query("device");
             std::string device =
                 device_value != nullptr ? *device_value : before.av1_device;
             const std::string* speed_value = req.query("speed");
             std::string speed =
                 speed_value != nullptr ? *speed_value : before.av1_speed;
             const int qp = query_int("qp", before.av1_qp);
             const int max_area =
                 query_int("max_area_percent", before.av1_max_area_percent);
             const int threads = query_int("threads", before.av1_threads);
             const int keyframe_interval = query_int(
                 "keyframe_interval_seconds",
                 before.keyframe_interval_seconds);
             const int stream_enter = query_int(
                 "stream_enter_percent", before.stream_enter_percent);
             const bool video_choice_changed =
                 req.query("video_mode") != nullptr ||
                 req.query("stream_codec") != nullptr;

             if (speed != "auto" && speed != "fast" && speed != "balanced" &&
                 speed != "quality") {
               resp.status(400).json_str(R"({"code":"invalid_speed"})");
               resp.end();
               return;
             }
             if (qp < 0 || qp > 63 || max_area < 0 || max_area > 100 ||
                 threads < 0 || threads > 64 || keyframe_interval < 0 ||
                 keyframe_interval > 60 || stream_enter < 1 ||
                 stream_enter > 100) {
               resp.status(400).json_str(R"({"code":"invalid_av1_params"})");
               resp.end();
               return;
             }
             bool known_device = device == "auto";
             for (const av1_encoder_device& candidate :
                  av1_encoder_devices()) {
               if (candidate.id == device && candidate.available) {
                 known_device = true;
                 break;
               }
             }
             // Keep a saved CPU choice valid on a build without SVT-AV1, so
             // the preference survives a reinstall of the same core.
             if (!known_device && device == "cpu-svt") known_device = true;
             if (!known_device) {
               resp.status(400).json_str(R"({"code":"invalid_device"})");
               resp.end();
               return;
             }
             deps.auth->set_av1_encoding(enabled, device, speed, qp,
                                         max_area, threads, full_frame);
             deps.auth->set_keyframe_interval_seconds(keyframe_interval);
             deps.auth->set_stream_enter_percent(stream_enter);
             // Video path: stream / mixed / tiles.
             if (const std::string* mode = req.query("video_mode");
                 mode != nullptr && !deps.auth->set_video_mode(*mode)) {
               resp.status(400).json_str(R"({"code":"invalid_video_mode"})");
               resp.end();
               return;
             }
             // Pinned stream codec: auto keeps the hardware-first ladder.
             if (const std::string* codec = req.query("stream_codec");
                 codec != nullptr && !deps.auth->set_stream_codec(*codec)) {
               resp.status(400).json_str(R"({"code":"invalid_codec"})");
               resp.end();
               return;
             }
             if (deps.capture) {
               av1_encoding_settings applied;
               applied.device = device;
               applied.speed = speed;
               applied.qp = qp;
               applied.max_area_percent = max_area;
               applied.threads = threads;
               applied.full_frame = full_frame;
               deps.capture->set_av1_settings(applied);
               deps.capture->set_keyframe_interval_ms(
                   keyframe_interval > 0 ? keyframe_interval * 1000 : 120000);
               deps.capture->set_stream_enter_percent(stream_enter);
              deps.capture->set_av1_enabled(enabled);
               if (video_choice_changed) {
                 // The settings page changes video_mode / stream_codec here.
                 // Apply the same group of capture calls as the socket
                 // video-mode/stream-codec messages, otherwise the stored
                 // choice alone leaves the capture's forced/locked flags (and
                 // codec allow bits) stale and the movement heuristic drops
                 // "仅使用视频流" back to tiles.
                 const app_settings after = deps.auth->settings();
                 apply_video_choice(*deps.capture, after.video_mode,
                                    after.stream_codec);
               }
             }
             log_remote_setting_change(req, "encoding");
             resp.set_header("Cache-Control", "no-store").json(encoding_json());
             resp.end();
           });

  app.get("/api/settings",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            if (!deps.auth) {
              resp.status(503).json_str(R"({"code":"settings_unavailable"})");
              resp.end();
              return;
            }
            const app_settings settings = deps.auth->settings();
            uvcpp_json j;
            j["allow_remote_access"] = settings.allow_remote_access;
            j["host_only"] = settings.host_only;
            j["allow_web_client"] = settings.allow_web_client;
            j["discovery_enabled"] = settings.discovery_enabled;
            j["allow_access_requests"] = settings.allow_access_requests;
            j["access_policy"] = settings.access_policy;
            j["allow_sync_between_sessions"] =
                settings.allow_sync_between_sessions;
            j["encrypt_remote"] = settings.encrypt_remote;
            j["encrypt_lan"] = settings.encrypt_lan;
            j["file_sandbox"] = settings.file_sandbox;
            j["file_sandbox_roots"] = settings.file_sandbox_roots;
            j["download_root"] = effective_download_root(settings);
            j["download_root_default"] = default_download_root();
            j["terminal_enabled"] = settings.terminal_enabled;
            j["show_remote_cursor"] = settings.show_remote_cursor;
            j["port_forward_enabled"] = settings.port_forward_enabled;
            j["ip_allowlist"] = settings.ip_allowlist;
            j["device_name"] = settings.device_name;
            j["avatar"] = settings.avatar;
            j["server_enabled"] = settings.server_enabled;
            j["server_insecure_tls"] = settings.server_insecure_tls;
            j["stun_server"] = settings.stun_server;
            j["network"]["ipv6_enabled"] = settings.net_ipv6_enabled;
            j["network"]["family_preference"] =
                settings.net_family_preference;
            j["long_term_code"] = settings.long_term_code;
            j["audio_quality"] = settings.audio_quality;
            // The listener is always on the wildcard (`::`, dual-stack);
            // access toggles apply at once.
            j["restart_required"] = false;
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  const auto save_settings_handler =
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!remote_ok(req, deps)) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!deps.auth) {
               resp.status(503).json_str(R"({"code":"settings_unavailable"})");
               resp.end();
               return;
             }
             const app_settings before = deps.auth->settings();

             // Address-family policy: accept the settings-file keys
             // (`net_ipv6_enabled`, `net_family_preference`) and the bare
             // API field names, from either the query string or a JSON body
             // (`{network:{ipv6_enabled,family_preference}}`). Validate both
             // before the first setter so a bad value changes nothing.
             bool has_ipv6 = false;
             bool has_preference = false;
             std::string ipv6_text;
             std::string preference_text;
             auto network_value = [](const uvcpp_json& object, const char* key,
                                     std::string& out, bool& present) {
               if (!object.is_object()) return;
               const auto it = object.find(key);
               if (it == object.end() || it->is_null()) return;
               if (it->is_boolean()) {
                 out = it->get<bool>() ? "1" : "0";
                 present = true;
               } else if (it->is_number()) {
                 const double value = it->get<double>();
                 out = value == 1.0 ? "1" : (value == 0.0 ? "0" : "\x01");
                 present = true;
               } else if (it->is_string()) {
                 out = it->get<std::string>();
                 present = true;
               } else {
                 // Keep the value non-empty and invalid so validation rejects
                 // it instead of silently treating the field as absent.
                 out = "\x01";
                 present = true;
               }
             };
             if (req.body_size() > 0) {
               try {
                 const uvcpp_json body = uvcpp_json::parse(req.body_str());
                 if (body.is_object()) {
                   const auto network_it = body.find("network");
                   if (network_it != body.end()) {
                     network_value(*network_it, "ipv6_enabled", ipv6_text,
                                   has_ipv6);
                     network_value(*network_it, "family_preference",
                                   preference_text, has_preference);
                     network_value(*network_it, "net_ipv6_enabled", ipv6_text,
                                   has_ipv6);
                     network_value(*network_it, "net_family_preference",
                                   preference_text, has_preference);
                   }
                   network_value(body, "net_ipv6_enabled", ipv6_text,
                                 has_ipv6);
                   network_value(body, "ipv6_enabled", ipv6_text, has_ipv6);
                   network_value(body, "net_family_preference", preference_text,
                                 has_preference);
                   network_value(body, "family_preference", preference_text,
                                 has_preference);
                 }
               } catch (...) {
                 resp.status(400).json_str(R"({"code":"invalid_json"})");
                 resp.end();
                 return;
               }
             }
             if (const std::string* value = req.query("net_ipv6_enabled")) {
               ipv6_text = *value;
               has_ipv6 = true;
             } else if (const std::string* value = req.query("ipv6_enabled")) {
               ipv6_text = *value;
               has_ipv6 = true;
             }
             if (const std::string* value =
                     req.query("net_family_preference")) {
               preference_text = *value;
               has_preference = true;
             } else if (const std::string* value =
                            req.query("family_preference")) {
               preference_text = *value;
               has_preference = true;
             }
             bool network_ipv6 = before.net_ipv6_enabled;
             if (has_ipv6) {
               std::string lower = ipv6_text;
               for (char& c : lower) {
                 if (c >= 'A' && c <= 'Z') {
                   c = static_cast<char>(c - 'A' + 'a');
                 }
               }
               if (lower == "1" || lower == "true" || lower == "yes" ||
                   lower == "on") {
                 network_ipv6 = true;
               } else if (lower == "0" || lower == "false" || lower == "no" ||
                          lower == "off") {
                 network_ipv6 = false;
               } else {
                 resp.status(400).json_str(
                     R"({"type":"error","code":"invalid_ipv6_enabled","error":"net_ipv6_enabled must be 0 or 1"})");
                 resp.end();
                 return;
               }
             }
             std::string network_preference = before.net_family_preference;
             if (has_preference) {
               net::dial_family_preference parsed_preference =
                   net::dial_family_preference::automatic;
               if (!net::parse_dial_family_preference(preference_text,
                                                      parsed_preference)) {
                 resp.status(400).json_str(
                     R"({"type":"error","code":"invalid_family_preference","error":"net_family_preference must be auto, ipv6 or ipv4"})");
                 resp.end();
                 return;
               }
               network_preference =
                   net::dial_family_preference_name(parsed_preference);
             }

             auto flag = [&req](const char* name, bool fallback) {
               const std::string* value = req.query(name);
               if (value == nullptr) return fallback;
               return *value == "1" || *value == "true" || *value == "yes";
             };
             const bool allow_remote = flag("allow_remote", before.allow_remote_access);
             const bool host_only = flag("host_only", before.host_only);
             const bool allow_web = flag("allow_web", before.allow_web_client);
             const bool discovery = flag("discovery", before.discovery_enabled);
             const bool access_requests =
                 flag("access_requests", before.allow_access_requests);
             const bool sync_between_sessions = flag(
                 "sync_between_sessions",
                 before.allow_sync_between_sessions);
             const bool encrypt_remote =
                 flag("encrypt_remote", before.encrypt_remote);
             const bool encrypt_lan = flag("encrypt_lan", before.encrypt_lan);
             const bool file_sandbox =
                 flag("file_sandbox", before.file_sandbox);
             const bool terminal_enabled =
                 flag("terminal_enabled", before.terminal_enabled);
             const bool server_insecure_tls =
                 flag("server_insecure_tls", before.server_insecure_tls);
             const bool show_remote_cursor =
                 flag("show_remote_cursor", before.show_remote_cursor);
             const bool port_forward_enabled = flag(
                 "port_forward_enabled", before.port_forward_enabled);
             const std::string* sandbox_roots =
                 req.query("file_sandbox_roots");
             // Validate the allowlist before applying any other change, so an
             // invalid list cannot leave the request half-applied. An empty
             // value clears the restriction.
             const std::string* allowlist_text = req.query("ip_allowlist");
             if (allowlist_text != nullptr) {
               allowlist parsed;
               allowlist_error allowlist_error;
               if (!allowlist_parse(*allowlist_text, parsed,
                                    &allowlist_error)) {
                 uvcpp_json body;
                 body["type"] = "error";
                 body["code"] = "invalid_ip_allowlist";
                 body["entry"] = allowlist_error.entry;
                 body["message"] = allowlist_error.message;
                 resp.status(400).json(body);
                 resp.end();
                 return;
               }
             }
             // A bad storage root must not leave the other settings
             // half-applied, so validate it before the first setter below.
             // An empty value restores the platform default.
             const std::string* download_root = req.query("download_root");
             download_root_check storage_check;
             if (download_root != nullptr && !download_root->empty()) {
               storage_check = validate_download_root(*download_root);
               if (!storage_check.ok) {
                 uvcpp_json body;
                 body["type"] = "error";
                 body["code"] = "bad_download_root";
                 body["reason"] =
                     download_root_error_name(storage_check.error);
                 body["message"] = storage_check.message;
                 resp.status(400).json(body);
                 resp.end();
                 return;
               }
             }
             // Audio quality changes the samples on the wire, so validate it
             // before applying the other fields.
             const std::string* audio_quality = req.query("audio_quality");
             if (audio_quality != nullptr && *audio_quality != "high" &&
                 *audio_quality != "balanced" && *audio_quality != "low") {
               resp.status(400).json_str(
                   R"({"code":"invalid_audio_quality"})");
               resp.end();
               return;
             }
             const std::string* stun = req.query("stun");
             if (stun != nullptr && !deps.auth->set_stun_server(*stun)) {
               resp.status(400).json_str(R"({"code":"invalid_stun"})");
               resp.end();
               return;
             }
             const std::string* name = req.query("name");
             deps.auth->update_access(allow_remote, allow_web, discovery,
                                      name != nullptr ? *name : std::string());
             deps.auth->set_host_only(host_only);
             deps.auth->set_allow_access_requests(access_requests);
             // The host-wide default for new sessions. A live session keeps
             // the mask it was created with unless the local user changes it
             // through /api/sessions/access.
             const std::string* access_policy = req.query("access_policy");
             if (access_policy != nullptr &&
                 !deps.auth->set_access_policy(*access_policy)) {
               resp.status(400).json_str(R"({"code":"invalid_access_policy"})");
               resp.end();
               return;
             }
             deps.auth->set_allow_sync_between_sessions(sync_between_sessions);
             deps.auth->set_transport_security(encrypt_remote, encrypt_lan);
             if (audio_quality != nullptr) {
               deps.auth->set_audio_quality(*audio_quality);
               // Apply it now. The next audible packet carries a resume
               // marker with the new rate/channels, so a live viewer
               // rebuilds its player instead of playing at the old rate.
               if (deps.audio) deps.audio->set_quality(*audio_quality);
             }
             deps.auth->set_file_sandbox(
                 file_sandbox,
                 sandbox_roots != nullptr ? *sandbox_roots
                                          : before.file_sandbox_roots);
             if (download_root != nullptr) {
               deps.auth->set_download_root(*download_root);
             }
             deps.auth->set_terminal_enabled(terminal_enabled);
             // The next directory request rebuilds its TLS context, so the
             // switch applies immediately without a restart.
             deps.auth->set_server_insecure_tls(server_insecure_tls);
             deps.auth->set_show_remote_cursor(show_remote_cursor);
             // Apply it to the live capture source now: the next capture tick
             // stops polling the host pointer (and clears the viewer's
             // cursor) or resumes reporting it, without restarting the
             // session.
             if (deps.capture) {
               deps.capture->set_show_remote_cursor(show_remote_cursor);
             }
             // The session controller reads this through a live callback, so
             // the next forward-open is refused or allowed without a restart.
             deps.auth->set_port_forward_enabled(port_forward_enabled);
             if (allowlist_text != nullptr) {
               deps.auth->set_ip_allowlist(*allowlist_text);
             }
             if (has_ipv6 || has_preference) {
               if (!deps.auth->set_network_settings(network_ipv6,
                                                    network_preference)) {
                 resp.status(400).json_str(
                     R"({"type":"error","code":"invalid_family_preference"})");
                 resp.end();
                 return;
               }
             }
             const app_settings after = deps.auth->settings();
             if (!before.server_insecure_tls && after.server_insecure_tls) {
               // Turning certificate verification off weakens every later
               // directory request, so audit it even for a loopback write:
               // the peer and the line's timestamp say who and when.
               std::vector<diag_field> fields;
               fields.push_back({"peer", req.peer_ip()});
               fields.push_back({"setting", "server_insecure_tls"});
               diag().log(diag_level::warn, "settings.security",
                          "server certificate verification disabled", fields);
             }
             if (deps.on_access_changed &&
                 after.allow_remote_access != before.allow_remote_access) {
               // The QUIC listener cannot attribute a UDP peer, so it binds
               // loopback while remote access is off and moves to the
               // configured interface when the switch flips.
               deps.on_access_changed(after.allow_remote_access);
             }
             if (deps.discovery) {
               deps.discovery->set_enabled(after.allow_remote_access &&
                                           after.discovery_enabled);
             }
             if (!after.allow_remote_access && deps.registry) {
               // Close active non-loopback WebSocket sessions immediately;
               // new TCP connections are rejected by the connection hook.
               for (const session_info& session : deps.registry->snapshot()) {
                 const std::shared_ptr<session_transport> transport =
                     session.transport.lock();
                 if (!transport) continue;
                 // `session_closed_on_lan_disable` skips a transport that
                 // cannot name its peer (the direct QUIC stream): its listener
                 // rebind in on_access_changed drops those sessions instead.
                 if (session_closed_on_lan_disable(session.peer_ip,
                                                   transport->name())) {
                   transport->close(transport_close::going_away,
                                    "LAN access disabled");
                 }
               }
             }
             uvcpp_json j;
             j["allow_remote_access"] = after.allow_remote_access;
             j["host_only"] = after.host_only;
             j["allow_web_client"] = after.allow_web_client;
             j["discovery_enabled"] = after.discovery_enabled;
             j["allow_access_requests"] = after.allow_access_requests;
             j["access_policy"] = after.access_policy;
             j["allow_sync_between_sessions"] =
                 after.allow_sync_between_sessions;
             j["encrypt_remote"] = after.encrypt_remote;
             j["encrypt_lan"] = after.encrypt_lan;
             j["file_sandbox"] = after.file_sandbox;
             j["file_sandbox_roots"] = after.file_sandbox_roots;
             j["download_root"] = effective_download_root(after);
             j["download_root_default"] = default_download_root();
             j["terminal_enabled"] = after.terminal_enabled;
             j["server_insecure_tls"] = after.server_insecure_tls;
             j["show_remote_cursor"] = after.show_remote_cursor;
             j["port_forward_enabled"] = after.port_forward_enabled;
             j["ip_allowlist"] = after.ip_allowlist;
             j["stun_server"] = after.stun_server;
             j["network"]["ipv6_enabled"] = after.net_ipv6_enabled;
             j["network"]["family_preference"] =
                 after.net_family_preference;
             j["device_name"] = after.device_name;
             j["audio_quality"] = after.audio_quality;
             j["restart_required"] = false;
             // One line per remote save, naming only the fields that actually
             // changed. Values (which can be a code or a path) are never
             // written; names are enough to audit a remote settings change.
             std::string changed;
             const auto note = [&changed](bool same, const char* key) {
               if (same) return;
               if (!changed.empty()) changed += ",";
               changed += key;
             };
             note(before.allow_remote_access == after.allow_remote_access,
                  "allow_remote_access");
             note(before.host_only == after.host_only, "host_only");
             note(before.allow_web_client == after.allow_web_client,
                  "allow_web_client");
             note(before.discovery_enabled == after.discovery_enabled,
                  "discovery_enabled");
             note(before.allow_access_requests == after.allow_access_requests,
                  "allow_access_requests");
             note(before.access_policy == after.access_policy, "access_policy");
             note(before.allow_sync_between_sessions ==
                      after.allow_sync_between_sessions,
                  "allow_sync_between_sessions");
             note(before.encrypt_remote == after.encrypt_remote,
                  "encrypt_remote");
             note(before.encrypt_lan == after.encrypt_lan, "encrypt_lan");
             note(before.file_sandbox == after.file_sandbox, "file_sandbox");
             note(before.file_sandbox_roots == after.file_sandbox_roots,
                  "file_sandbox_roots");
             note(before.download_root == after.download_root,
                  "download_root");
             note(before.terminal_enabled == after.terminal_enabled,
                  "terminal_enabled");
             note(before.server_insecure_tls == after.server_insecure_tls,
                  "server_insecure_tls");
             note(before.port_forward_enabled == after.port_forward_enabled,
                  "port_forward_enabled");
             note(before.ip_allowlist == after.ip_allowlist, "ip_allowlist");
             note(before.stun_server == after.stun_server, "stun_server");
             note(before.net_ipv6_enabled == after.net_ipv6_enabled,
                  "net_ipv6_enabled");
             note(before.net_family_preference ==
                      after.net_family_preference,
                  "net_family_preference");
             note(before.device_name == after.device_name, "device_name");
             note(before.audio_quality == after.audio_quality,
                  "audio_quality");
             log_remote_setting_change(req, changed.empty() ? "-" : changed);
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           };
  app.post("/api/settings", save_settings_handler);
  app.put("/api/settings", save_settings_handler);

  // Avatar update. The image data URL is too large for a query string, so the
  // local UI posts a small JSON object.
  // UI preferences (UI mode, saved devices, recents) live in ui.json because
  // the core port changes every launch and localStorage is origin-scoped.
  // ---- Port mapping (controller side) ---------------------------------
  // The listener belongs to the host that owns the tunnel, so the bearer-token
  // guard above decides who may reach these routes: the local UI, or a remote
  // session authenticated with /api/login. Ports never travel as secrets, and
  // the manager still gates every forward-open per session.
  app.get("/api/portmap",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            if (!deps.port_forward) {
              send_portmap_error(resp, portmap_error::port_forward_disabled);
              return;
            }
            uvcpp_json out;
            out["code"] = "ok";
            uvcpp_json list = uvcpp_json::array();
            for (const port_mapping& mapping :
                 deps.port_forward->mappings()) {
              list.push_back(port_mapping_json(mapping));
            }
            out["mappings"] = std::move(list);
            resp.set_header("Cache-Control", "no-store").json(out);
            resp.end();
          });

  app.get("/api/portmap/presets",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
             uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            std::size_t count = 0;
            const portmap_preset* presets = portmap_presets(count);
            uvcpp_json out;
            out["code"] = "ok";
            uvcpp_json list = uvcpp_json::array();
            for (std::size_t i = 0; i < count; ++i) {
              uvcpp_json preset;
              preset["id"] = presets[i].id;
              preset["port"] = presets[i].port;
              list.push_back(std::move(preset));
            }
            out["presets"] = std::move(list);
            resp.set_header("Cache-Control", "no-store").json(out);
            resp.end();
          });

  app.post("/api/portmap",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!remote_ok(req, deps)) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             if (!deps.port_forward) {
               send_portmap_error(resp, portmap_error::port_forward_disabled);
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"bad_request"})");
               resp.end();
               return;
             }
             if (!body.is_object()) {
               resp.status(400).json_str(R"({"code":"bad_request"})");
               resp.end();
               return;
             }
             port_mapping mapping;
             long long listen_port = 0;
             if (body.contains("listen_port")) {
               if (!json_integral(body, "listen_port", listen_port) ||
                   !portmap_valid_port(listen_port, true)) {
                 send_portmap_error(resp, portmap_error::bad_port);
                 return;
               }
             }
             mapping.listen_port = static_cast<uint16_t>(listen_port);
             std::string target_host;
             bool has_target_host = false;
             if (!json_host(body, "target_host", target_host,
                            has_target_host) ||
                 (has_target_host &&
                  !portmap_valid_host(target_host))) {
               send_portmap_error(resp, portmap_error::bad_target);
               return;
             }
             long long target_port = 0;
             if (!json_integral(body, "target_port", target_port) ||
                 !portmap_valid_port(target_port, false)) {
               send_portmap_error(resp, portmap_error::bad_port);
               return;
             }
             // listen_port 0 means "let the system pick"; listen_host is
             // loopback by default because exposing a tunnel on every
             // interface should be an explicit choice.
             std::string listen_host = "127.0.0.1";
             bool has_listen_host = false;
             if (!json_host(body, "listen_host", listen_host,
                            has_listen_host) ||
                 (has_listen_host && !portmap_valid_host(listen_host))) {
               send_portmap_error(resp, portmap_error::bad_target);
               return;
             }
             mapping.listen_host = listen_host;
             mapping.target_host =
                 has_target_host ? target_host : std::string("127.0.0.1");
             mapping.target_port = static_cast<uint16_t>(target_port);
             if (body.contains("enabled")) {
               const auto it = body.find("enabled");
               if (!it->is_boolean()) {
                 resp.status(400).json_str(R"({"code":"bad_request"})");
                 resp.end();
                 return;
               }
               mapping.enabled = it->get<bool>();
             }
             std::string error;
             if (!deps.port_forward->add(mapping, error)) {
               send_portmap_error(resp,
                                  portmap_error_from_manager(error));
               return;
             }
             uvcpp_json out;
             out["code"] = "ok";
             out["mapping"] = port_mapping_json(mapping);
             // Kept top-level for callers that only need the OS-assigned
             // port after asking for 0.
             out["listen_port"] = mapping.listen_port;
             log_remote_setting_change(req, "portmap.add");
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  app.patch("/api/portmap/:id",
            [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                   uvcpp_web_next) {
              if (!remote_ok(req, deps)) {
                resp.status(403).json_str(R"({"code":"loopback_only"})");
                resp.end();
                return;
              }
              if (!deps.port_forward) {
                send_portmap_error(resp,
                                   portmap_error::port_forward_disabled);
                return;
              }
              uint64_t id = 0;
              if (!parse_mapping_id(req.param("id"), id)) {
                send_portmap_error(resp, portmap_error::not_found);
                return;
              }
              uvcpp_json body;
              try {
                body = uvcpp_json::parse(req.body_str());
              } catch (...) {
                resp.status(400).json_str(R"({"code":"bad_request"})");
                resp.end();
                return;
              }
              if (!body.is_object()) {
                resp.status(400).json_str(R"({"code":"bad_request"})");
                resp.end();
                return;
              }
              port_mapping current;
              if (!deps.port_forward->get(id, current)) {
                send_portmap_error(resp, portmap_error::not_found);
                return;
              }
              bool has_enabled = false;
              bool enabled = current.enabled;
              if (body.contains("enabled")) {
                const auto it = body.find("enabled");
                if (!it->is_boolean()) {
                  resp.status(400).json_str(R"({"code":"bad_request"})");
                  resp.end();
                  return;
                }
                has_enabled = true;
                enabled = it->get<bool>();
              }
              std::string target_host = current.target_host;
              bool has_target_host = false;
              if (!json_host(body, "target_host", target_host,
                             has_target_host) ||
                  (has_target_host &&
                   !portmap_valid_host(target_host))) {
                send_portmap_error(resp, portmap_error::bad_target);
                return;
              }
              long long target_port = current.target_port;
              bool has_target_port = false;
              if (body.contains("target_port")) {
                if (!json_integral(body, "target_port", target_port) ||
                    !portmap_valid_port(target_port, false)) {
                  send_portmap_error(resp, portmap_error::bad_port);
                  return;
                }
                has_target_port = true;
              }
              if (!has_enabled && !has_target_host && !has_target_port) {
                resp.status(400).json_str(R"({"code":"bad_request"})");
                resp.end();
                return;
              }
              std::string error;
              if (has_enabled && enabled != current.enabled) {
                if (!deps.port_forward->set_enabled(id, enabled, error)) {
                  send_portmap_error(resp,
                                     portmap_error_from_manager(error));
                  return;
                }
              }
              // A target edit only changes where the *next* accepted
              // connection goes; the listener and live streams stay put.
              if (has_target_host || has_target_port) {
                if (!deps.port_forward->set_target(
                        id, target_host,
                        static_cast<uint16_t>(target_port), error)) {
                  send_portmap_error(resp,
                                     portmap_error_from_manager(error));
                  return;
                }
              }
              port_mapping updated;
              deps.port_forward->get(id, updated);
              uvcpp_json out;
              out["code"] = "ok";
              out["mapping"] = port_mapping_json(updated);
              std::string changed;
              if (has_enabled) changed += "enabled";
              if (has_target_host || has_target_port) {
                if (!changed.empty()) changed += ",";
                changed += "target";
              }
              log_remote_setting_change(req,
                                        "portmap.update:" + changed);
              resp.set_header("Cache-Control", "no-store").json(out);
              resp.end();
            });

  app.del("/api/portmap/:id",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            if (!deps.port_forward) {
              send_portmap_error(resp, portmap_error::port_forward_disabled);
              return;
            }
            uint64_t id = 0;
            if (!parse_mapping_id(req.param("id"), id)) {
              send_portmap_error(resp, portmap_error::not_found);
              return;
            }
            port_mapping current;
            if (!deps.port_forward->get(id, current)) {
              send_portmap_error(resp, portmap_error::not_found);
              return;
            }
            std::string error;
            if (!deps.port_forward->remove(id, error)) {
              send_portmap_error(resp, portmap_error_from_manager(error));
              return;
            }
            uvcpp_json out;
            out["code"] = "ok";
            log_remote_setting_change(req, "portmap.remove");
            resp.set_header("Cache-Control", "no-store").json(out);
            resp.end();
          });

  app.get("/api/ui-preferences",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.ui) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            resp.set_header("Cache-Control", "no-store").json(deps.ui->get());
            resp.end();
          });
  app.post("/api/ui-preferences",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.ui) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"invalid_ui_state"})");
               resp.end();
               return;
             }
             std::string err;
             if (!deps.ui->save(body, err)) {
               uvcpp_json out;
               out["code"] = "invalid_ui_state";
               out["message"] = err;
               resp.status(400).json(out);
               resp.end();
               return;
             }
             resp.set_header("Cache-Control", "no-store").json(deps.ui->get());
             resp.end();
           });

  app.post("/api/avatar",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!remote_ok(req, deps) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"invalid_avatar"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("avatar") ||
                 !body["avatar"].is_string()) {
               resp.status(400).json_str(R"({"code":"invalid_avatar"})");
               resp.end();
               return;
             }
             std::string error;
             if (!deps.auth->set_avatar(body["avatar"].get<std::string>(),
                                        error)) {
               uvcpp_json out;
               out["code"] = "invalid_avatar";
               out["message"] = error;
               resp.status(400).json(out);
               resp.end();
               return;
             }
             uvcpp_json out;
             out["avatar"] = deps.auth->settings().avatar;
             log_remote_setting_change(req, "avatar");
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  // Domain ("channel") code management. The code itself is issued by the
  // directory; the local UI only asks it to join or rotate.
  app.post("/api/domain",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.server) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             uvcpp_json body;
             try {
               body = uvcpp_json::parse(req.body_str());
             } catch (...) {
               resp.status(400).json_str(R"({"code":"invalid_domain"})");
               resp.end();
               return;
             }
             if (!body.is_object() || !body.contains("action") ||
                 !body["action"].is_string()) {
               resp.status(400).json_str(R"({"code":"invalid_domain"})");
               resp.end();
               return;
             }
             const std::string action = body["action"].get<std::string>();
             const std::string code =
                 body.contains("code") && body["code"].is_string()
                     ? body["code"].get<std::string>()
                     : std::string();
             std::string error;
             if (!deps.server->set_domain(action, code, error)) {
               uvcpp_json out;
               out["code"] = error == "no such domain code"
                                 ? "unknown_domain"
                                 : "domain_failed";
               out["message"] = error;
               resp.status(error == "no such domain code" ? 404 : 400)
                   .json(out);
               resp.end();
               return;
             }
             const server_status status = deps.server->status();
             uvcpp_json out;
             out["domain"] = status.domain;
             out["domain_valid"] = status.domain_valid;
             resp.set_header("Cache-Control", "no-store").json(out);
             resp.end();
           });

  app.get("/api/domain/devices",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!is_loopback_peer(req.peer_ip()) || !deps.server) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            std::vector<domain_peer> peers;
            std::string error;
            if (!deps.server->list_domain_devices(peers, error)) {
              uvcpp_json out;
              out["code"] = error == "no such domain code"
                                ? "unknown_domain"
                                : "domain_failed";
              out["message"] = error;
              resp.status(error == "no such domain code" ? 404 : 400)
                  .json(out);
              resp.end();
              return;
            }
            const server_status status = deps.server->status();
            uvcpp_json out;
            out["domain"] = status.domain;
            out["domain_valid"] = status.domain_valid;
            out["devices"] = uvcpp_json::array();
            for (const domain_peer& peer : peers) {
              uvcpp_json item;
              item["id"] = peer.id;
              item["display_id"] = peer.display_id;
              item["name"] = peer.name;
              item["platform"] = peer.platform;
              item["avatar"] = peer.avatar;
              item["host"] = peer.host;
              item["port"] = peer.port;
              item["online"] = peer.online;
              item["last_seen_ms"] = peer.last_seen_ms;
              out["devices"].push_back(std::move(item));
            }
            resp.set_header("Cache-Control", "no-store").json(out);
            resp.end();
          });

  app.post("/api/auth/code",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* mode = req.query("mode");
             const std::string* value = req.query("value");
             int uses = 20;
             if (const std::string* uses_text = req.query("uses")) {
               try {
                 uses = std::stoi(*uses_text);
               } catch (...) {
                 uses = 20;
               }
             }
             std::string error;
             const code_view code = deps.auth->set_temp(
                 mode != nullptr ? *mode : std::string("multi"), uses,
                 value != nullptr ? *value : std::string(), error);
             if (!error.empty()) {
               uvcpp_json body;
               body["code"] = "invalid_code";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             uvcpp_json j;
             j["mode"] = code.mode;
             j["value"] = code.value;
             j["remaining"] = code.remaining;
             j["uses"] = code.uses;
             j["long_term_set"] = code.long_term_set;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/auth/code-policy",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* single = req.query("single");
             const std::string* multi = req.query("multi");
             const bool single_on = single == nullptr || *single != "0";
             const bool multi_on = multi == nullptr || *multi != "0";
             std::string error;
             const code_view code =
                 deps.auth->set_code_policy(single_on, multi_on, error);
             if (!error.empty()) {
               uvcpp_json body;
               body["code"] = "invalid_code";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             uvcpp_json j;
             j["mode"] = code.mode;
             j["value"] = code.value;
             j["remaining"] = code.remaining;
             j["uses"] = code.uses;
             j["long_term_set"] = code.long_term_set;
             j["single_enabled"] = code.single_enabled;
             j["multi_enabled"] = code.multi_enabled;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/auth/long-term",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* value = req.query("value");
             std::string error;
             const std::string updated = deps.auth->set_long_term(
                 value != nullptr ? *value : std::string(), error);
             if (updated.empty()) {
               uvcpp_json body;
               body["code"] = "invalid_code";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             uvcpp_json j;
             j["long_term_code"] = updated;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  // Two-factor authentication (TOTP, RFC 6238). Enrollment stays local-only:
  // the URI carries the shared secret, and confirming or removing the second
  // factor can lock the person at the machine out. Only the status (enabled or
  // not) is readable from an authenticated remote session so the settings page
  // can render the card.
  auto totp_body_field = [](uvcpp_web_request& req, const char* key,
                            const char* query_name) -> std::string {
    std::string value;
    if (req.body_size() > 0) {
      try {
        const uvcpp_json body = uvcpp_json::parse(req.body_str());
        if (body.is_object()) {
          const auto it = body.find(key);
          if (it != body.end() && it->is_string()) {
            value = it->get<std::string>();
          }
        }
      } catch (...) {
        // Fall through to the query string.
      }
    }
    if (value.empty()) {
      const std::string* query = req.query(query_name);
      if (query != nullptr) value = *query;
    }
    return value;
  };

  app.get("/api/2fa",
          [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            if (!remote_ok(req, deps) || !deps.auth) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const totp_view view = deps.auth->totp_status();
            uvcpp_json j;
            j["enabled"] = view.enabled;
            // The otpauth URI embeds the TOTP shared secret. A remote session
            // may learn whether 2FA is on (the status card needs that), but
            // only the loopback copy may read the secret itself.
            j["uri"] = is_loopback_peer(req.peer_ip()) ? view.uri : "";
            j["issuer"] = view.issuer;
            j["account"] = view.account;
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.post("/api/2fa/enable",
           [deps, totp_body_field](uvcpp_web_request& req,
                                   uvcpp_web_response& resp,
                                   uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string code =
                 totp_body_field(req, "code", "code");
             std::string error;
             if (!deps.auth->enable_totp(code, error)) {
               uvcpp_json body;
               body["code"] = "invalid_totp";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["enabled"] = true;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.post("/api/2fa/disable",
           [deps, totp_body_field](uvcpp_web_request& req,
                                   uvcpp_web_response& resp,
                                   uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip()) || !deps.auth) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string credential =
                 totp_body_field(req, "credential", "credential");
             std::string error;
             if (!deps.auth->disable_totp(credential, error)) {
               uvcpp_json body;
               body["code"] = "invalid_credential";
               body["message"] = error;
               resp.status(400).json(body);
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["enabled"] = false;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  app.get("/api/info",
          [deps, virtual_clipboard_service, device_public_id,
           clipboard_note, input_note](uvcpp_web_request& req,
                                       uvcpp_web_response& resp,
                                       uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            uvcpp_json j;
            j["service"] = MOLINK_CORE_SERVICE;
            j["product"] = MOLINK_PRODUCT_NAME;
            j["device_id"] = device_public_id();
            j["version"] = MOLINK_VERSION;
            j["protocol"] = protocol::kProtocolVersion;
            j["protocol_min"] = protocol::kProtocolMin;
            j["protocol_max"] = protocol::kProtocolMax;
            j["pid"] = current_pid();
    j["session_id"] = platform::process_session_id();
            j["uptime_ms"] = uptime_ms(deps.started_ms);
            j["bind"]["host"] = deps.config.host;
            j["bind"]["port"] = effective_port(deps);
            j["capabilities"]["screen_capture"] =
                deps.capture != nullptr && deps.capture->is_real();
            j["capabilities"]["input_injection"] =
                deps.input != nullptr && deps.input->available();
            j["capabilities"]["synthetic_frames"] =
                deps.capture != nullptr && !deps.capture->is_real();
            j["capabilities"]["websocket"] = true;
            j["capabilities"]["quic"] =
                deps.quic_available && deps.quic_available->load();
            j["capabilities"]["http3"] =
                deps.http3_available && deps.http3_available->load();
            // Input injection backend, the same name /healthz reports as
            // services.input (with "none" when the host was started with
            // --no-input) and the same reason it carries as input_note, so a
            // monitor can explain dropped clicks without a second request.
            {
              uvcpp_json input;
              input["backend"] =
                  deps.input ? deps.input->backend() : std::string("none");
              input["available"] =
                  deps.input != nullptr && deps.input->available();
              if (const std::string note = input_note(); !note.empty()) {
                input["note"] = note;
              }
              j["input"] = std::move(input);
            }
            j["capabilities"]["clipboard"] =
                deps.clipboard != nullptr && deps.clipboard->available();
            j["capabilities"]["clipboard_virtual"] =
                virtual_clipboard_service != nullptr &&
                virtual_clipboard_service->available();
            // Loopback audio the host can stream, the same answer as the
            // `audio.available` object right below and /api/device's chip.
            j["capabilities"]["audio"] =
                deps.audio != nullptr && deps.audio->available();
            // Clipboard backend, the same name /healthz reports as
            // services.clipboard ("disabled" on --no-clipboard, "none" when no
            // backend came up), always present so an old core can be told
            // apart from a host whose sync is switched off. The note is the
            // same reach-or-reason string /healthz carries.
            {
              uvcpp_json clipboard;
              clipboard["backend"] =
                  deps.clipboard
                      ? deps.clipboard->backend()
                      : (deps.clipboard_disabled ? std::string("disabled")
                                                 : std::string("none"));
              clipboard["available"] =
                  deps.clipboard != nullptr && deps.clipboard->available();
              if (const std::string note = clipboard_note(); !note.empty()) {
                clipboard["note"] = note;
              }
              j["clipboard"] = std::move(clipboard);
            }
            if (deps.capture) {
              j["capture"]["backend"] = deps.capture->backend();
              // The same availability answer /api/state, /api/device and
              // /healthz give: whether this is the platform's real grabber,
              // not the synthetic fallback. Without it a monitor reading
              // only /api/info cannot tell a working host from one that
              // answered "synthetic" because the grant was missing.
              j["capture"]["available"] = deps.capture->is_real();
              if (!deps.capture_note.empty()) {
                j["capture"]["note"] = deps.capture_note;
              }
              j["capture"]["running"] = deps.capture->running();
              j["capture"]["tile_size"] = deps.tile_size;
              j["capture"]["change_threshold"] = deps.change_threshold;
              const auto latest = deps.capture->latest();
              if (latest) {
                j["capture"]["screen_w"] = latest->width;
                j["capture"]["screen_h"] = latest->height;
              }
              const capture_stats stats = deps.capture->stats();
              j["capture"]["frames"] = stats.frames;
              j["capture"]["keyframes"] = stats.keyframes;
              j["capture"]["full_grabs"] = stats.full_grabs;
              j["capture"]["rect_grabs"] = stats.rect_grabs;
              j["capture"]["grab_skips"] = stats.grab_skips;
              j["capture"]["bytes"] = stats.bytes;
              j["capture"]["last_dirty_w"] = stats.last_dirty_w;
              j["capture"]["last_dirty_h"] = stats.last_dirty_h;
              // The monitor layout in the same shape /api/stats, /api/state
              // and /api/device carry.
              j["display"] = display_layout_json(deps.capture);
            }
            // Loopback audio sits next to input/clipboard/capture: the backend
            // name /healthz reports as services.audio (with "none" when off),
            // whether it is actually recording, and the reason/format note
            // /healthz carries as services.audio_note.
            {
              uvcpp_json audio;
              audio["available"] =
                  deps.audio != nullptr && deps.audio->available();
              audio["backend"] =
                  deps.audio ? deps.audio->backend() : std::string("none");
              if (!deps.audio_note.empty()) {
                audio["note"] = deps.audio_note;
              }
              j["audio"] = std::move(audio);
            }
            j["sessions"] = deps.registry->size();
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  app.get("/api/sessions",
          [deps](uvcpp_web_request&, uvcpp_web_response& resp,
                 uvcpp_web_next) {
            uvcpp_json list = uvcpp_json::array();
            const uint64_t now = now_ms();
            for (const session_info& s : deps.registry->snapshot()) {
              uvcpp_json item;
              item["id"] = s.id;
              item["session"] = s.public_id;
              item["peer_ip"] = s.peer_ip;
              item["peer_port"] = s.peer_port;
              item["authenticated"] = s.authenticated;
              item["connected_ms"] = s.connected_ms;
              item["idle_ms"] = now > s.last_seen_ms ? now - s.last_seen_ms : 0;
              item["frames_sent"] = s.frames_sent;
              item["stream_codec"] =
                  stream_choice_name(payload_stream_choice(s.stream_codec));
              item["stream_frames"] = s.stream_frames;
              item["stream_bytes"] = s.stream_bytes;
              if (const std::optional<uint32_t> kbps =
                      deps.registry->stream_kbps(s.id, now)) {
                item["stream_kbps"] = *kbps;
              }
              item["egress_drops"] = s.egress_drops;
              item["has_image"] = s.has_image;
              item["last_capture_seq"] = s.last_capture_seq;
              item["out_seq"] = s.out_seq;
              item["capabilities_mask"] = s.capabilities;
              uvcpp_json caps;
              const capability all[] = {
                  capability::screen,         capability::input,
                  capability::clipboard_read, capability::clipboard_write,
                  capability::files_read,     capability::files_write,
                  capability::audio,          capability::chat,
                  capability::logs,           capability::restart};
              for (capability value : all) {
                caps[capability_name(value)] =
                    has_capability(s.capabilities, value);
              }
              item["capabilities"] = std::move(caps);
              list.push_back(std::move(item));
            }
            uvcpp_json j;
            j["sessions"] = std::move(list);
            j["count"] = deps.registry->size();
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // One snapshot for the stats panel: the media window the host is currently
  // accumulating (`video.pipeline` still owns the 2 s boundaries; this only
  // peeks), the capture counters, and per-session channel state. Read-only, so
  // polling it never disturbs the diagnostic window.
  //
  // CPU is a cumulative counter, so the handler keeps the previous reading in
  // one sampler shared by every poll. The first call after startup only sets
  // the baseline; the panel polls every two seconds, so the second call has a
  // real interval to divide by.
  const auto cpu_sampler = std::make_shared<cpu_usage_sampler>();
  app.get("/api/stats",
          [deps, cpu_sampler, clipboard_note, input_note](
              uvcpp_web_request& req, uvcpp_web_response& resp,
              uvcpp_web_next) {
            if (!remote_ok(req, deps)) {
              resp.status(403).json_str(R"({"code":"loopback_only"})");
              resp.end();
              return;
            }
            const std::vector<session_info> sessions =
                deps.registry->snapshot();
            host_stats_input input;
            input.uptime_ms = uptime_ms(deps.started_ms);
            input.sessions = static_cast<uint32_t>(sessions.size());
            for (const session_info& s : sessions) {
              if (s.authenticated) ++input.authenticated_sessions;
            }
            const pipeline_snapshot pipe = video_pipeline().peek();
            input.pipeline = pipe;
            input.rss_bytes = platform::process_rss_bytes();
            input.rss_peak_bytes = platform::process_peak_rss_bytes();
            const auto sampled_at = std::chrono::steady_clock::now();
            const uint64_t now_us =
                static_cast<uint64_t>(std::chrono::duration_cast<
                                          std::chrono::microseconds>(
                                          sampled_at.time_since_epoch())
                                          .count());
            double cpu_percent = 0.0;
            if (cpu_sampler->add(platform::process_cpu_micros(), now_us,
                                 cpu_percent)) {
              input.cpu_percent = cpu_percent;
              input.cpu_measured = true;
            }
            const host_stats summary = summarise(input);

            uvcpp_json j;
            j["version"] = MOLINK_VERSION;
            j["totals"]["uptime_ms"] = summary.uptime_ms;
            j["totals"]["sessions"] = summary.sessions;
            j["totals"]["authenticated_sessions"] =
                summary.authenticated_sessions;
            j["totals"]["rss_bytes"] = summary.rss_bytes;
            j["totals"]["rss_peak_bytes"] = summary.rss_peak_bytes;
            j["totals"]["cpu_percent"] = summary.cpu_percent;
            j["totals"]["cpu_measured"] = summary.cpu_measured;
            uvcpp_json pipeline;
            pipeline["measured"] = summary.measured;
            pipeline["window_us"] = summary.window_us;
            pipeline["captured"] = summary.captured;
            pipeline["encoded"] = summary.encoded;
            pipeline["sent"] = summary.sent;
            pipeline["dropped"] = summary.dropped;
            pipeline["bytes"] = summary.bytes;
            pipeline["queue_depth"] = summary.queue_depth;
            pipeline["capture_fps"] = summary.capture_fps;
            pipeline["encode_fps"] = summary.encode_fps;
            pipeline["kbps"] = summary.kbps;
            pipeline["drop_ratio"] = summary.drop_ratio;
            pipeline["age_p95_us"] = summary.age_p95_us;
            pipeline["encode_p95_us"] = summary.encode_p95_us;
            pipeline["grab_p95_us"] = summary.grab_p95_us;
            pipeline["grab_max_us"] = summary.grab_max_us;
            pipeline["grabs"] = summary.grabs;
            pipeline["grab_skips"] = summary.grab_skips;
            // Liveness, not throughput: a still desktop produces no frames.
            // Frame age growing while read age stays small is idle; both
            // growing together means the capture loop is not running.
            pipeline["since_frame_ms"] = summary.since_frame_ms;
            pipeline["since_read_ms"] = summary.since_read_ms;
            // The ages only become an answer once something applies
            // thresholds to them. The host does it once, here, so the panel,
            // the `video.pipeline` line and the acceptance suite read the same
            // verdict: paused (nobody watching, the thread sleeps), unknown
            // (no read yet), stalled (a viewer is waiting but reads stopped),
            // idle (reads continue, the desktop is still) or live.
            pipeline["state"] = capture_liveness_name(classify_capture_liveness(
                pipe.sampled, pipe.since_read_us, pipe.since_frame_us,
                deps.capture && deps.capture->active()));
            j["pipeline"] = std::move(pipeline);
            if (deps.capture) {
              const capture_stats stats = deps.capture->stats();
              j["capture"]["backend"] = deps.capture->backend();
              // Same availability and reason pair /api/state, /api/device and
              // /healthz carry: the stats card prints the backend name, and
              // its hover tooltip needs to say whether this is the real
              // grabber or why the host is on synthetic frames.
              j["capture"]["available"] = deps.capture->is_real();
              if (!deps.capture_note.empty()) {
                j["capture"]["note"] = deps.capture_note;
              }
              j["capture"]["running"] = deps.capture->running();
              // The expectation behind `pipeline.state`: when this is false
              // the thread is asleep on purpose, so no age can be read as a
              // stall.
              j["capture"]["active"] = deps.capture->active();
              j["capture"]["frames"] = stats.frames;
              j["capture"]["keyframes"] = stats.keyframes;
              j["capture"]["bytes"] = stats.bytes;
              // The same counters /api/state already carries, plus the path
              // and the last tile scan: a panel can then explain why an idle
              // host still pays for reads without opening the log.
              j["capture"]["full_grabs"] = stats.full_grabs;
              j["capture"]["rect_grabs"] = stats.rect_grabs;
              // Slots the damage source ruled out before reading: with the two
              // read counters it gives the sampling rate the thread ran at, so
              // "still screen, one read a second" is a number here rather than
              // a claim in a comment.
              j["capture"]["grab_skips"] = stats.grab_skips;
              j["capture"]["tile_scan"] = stats.last_tile_scan;
              j["capture"]["tile_total"] = stats.last_tile_total;
              // What the damage source reported on the last slot that had any:
              // one rectangle is a local change, several mean the union covers
              // the gap between them and the read had to cover all of it.
              j["capture"]["damage_rects"] = stats.last_damage_rects;
              j["capture"]["damage_area"] = stats.last_damage_area;
              const std::string damage_mode = deps.capture->damage_mode();
              if (!damage_mode.empty()) {
                j["capture"]["damage"] = damage_mode;
              }

              // Monitors are host-wide: switching one moves every viewer on
              // this host, so the panel shows the same list a welcome carries.
              // An empty list means the backend cannot enumerate (Wayland
              // portal without a layout), which must not look like one screen.
              j["display"] = display_layout_json(deps.capture);
            }

            // Which backend injects input, beside the capture backend the
            // panel already prints. Same names and reach note as /healthz:
            // a host started with --no-input answers "none" instead of
            // leaving the key out, and a backend that cannot reach the
            // desktop (no Accessibility grant) says so in `note` before the
            // first viewer wonders why its clicks do nothing.
            uvcpp_json input_info;
            input_info["backend"] = deps.input ? deps.input->backend() : "none";
            input_info["available"] =
                deps.input != nullptr && deps.input->available();
            if (const std::string note = input_note(); !note.empty()) {
              input_info["note"] = note;
            }
            j["input"] = std::move(input_info);

            // Loopback is reported on its own window (peek_stats), separate
            // from the diagnostic take, so a two-second poll does not make the
            // periodic log line look idle. A host without audio still says so
            // instead of leaving the field out and looking like an old core.
            // The note is the same one /healthz carries: the device format
            // when a backend runs, the reason when it is off, so the panel
            // does not have to say "unavailable" without saying why.
            const bool audio_available = deps.audio && deps.audio->available();
            uvcpp_json audio;
            audio["available"] = audio_available;
            if (!deps.audio_note.empty()) {
              audio["note"] = deps.audio_note;
            }
            if (audio_available) {
              const audio_hub_stats stats = deps.audio->peek_stats();
              audio["backend"] = deps.audio->backend();
              audio["quality"] = deps.audio->quality();
              audio["sample_rate"] = stats.sample_rate;
              audio["channels"] = stats.channels;
              audio["listeners"] = stats.listeners;
              audio["sent_packets"] = stats.sent_packets;
              audio["muted_packets"] = stats.muted_packets;
              audio["kbps"] = stats.kbps;
            }
            j["audio"] = std::move(audio);

            // Clipboard: the totals a user's question needs ("did the copy
            // land, did the formatting survive") as numbers instead of log
            // lines, in both directions. Viewer -> host: `applied` counts
            // copies written to this machine's clipboard, `applied_rich` the
            // subset that published `text/html`, and the `html_dropped_*` pair
            // counts fragments that arrived but could not be published while
            // the plain text landed. Host -> viewer: `announced` counts copies
            // made here and offered to the viewers, `announced_rich` those that
            // carried formatting, `announced_unrouted` those no viewer took —
            // the difference between "the other side never got it" and "the
            // other side was not there to get it".
            // Lifetime values, like every other total here: a host that has
            // never seen a copy reports zeros, which is not the same as an
            // older core that omits the object.
            //
            // Pictures get their own counters because they take a different
            // road: one virtual file over the pull channel. A viewer that is
            // connected and on the clipboard channel but cannot pull receives
            // nothing, and only `images_unrouted` says so — the text totals
            // would keep looking healthy.
            {
              const clipboard_sync_counters& counts = clipboard_counters();
              uvcpp_json clipboard;
              clipboard["available"] =
                  deps.clipboard && deps.clipboard->available();
              clipboard["backend"] =
                  deps.clipboard ? deps.clipboard->backend()
                                 : (deps.clipboard_disabled
                                        ? std::string("disabled")
                                        : std::string("none"));
              clipboard["rich_text"] =
                  deps.clipboard && deps.clipboard->supports_rich_text();
              clipboard["disabled"] = deps.clipboard_disabled;
              // Reach-or-reason, the same string /healthz reports as
              // services.clipboard_note: a Wayland host bridges the X11
              // selection, and a backend that never started explains itself
              // here instead of only on the host's stderr.
              if (const std::string note = clipboard_note(); !note.empty()) {
                clipboard["note"] = note;
              }
              clipboard["applied"] =
                  counts.applied.load(std::memory_order_relaxed);
              clipboard["applied_rich"] =
                  counts.applied_rich.load(std::memory_order_relaxed);
              clipboard["html_dropped_too_large"] =
                  counts.html_dropped_too_large.load(std::memory_order_relaxed);
              clipboard["html_dropped_no_rich_text"] =
                  counts.html_dropped_no_rich_text.load(
                      std::memory_order_relaxed);
              clipboard["announced"] =
                  counts.announced.load(std::memory_order_relaxed);
              clipboard["announced_rich"] =
                  counts.announced_rich.load(std::memory_order_relaxed);
              clipboard["announced_unrouted"] =
                  counts.announced_unrouted.load(std::memory_order_relaxed);
              clipboard["images_announced"] =
                  counts.images_announced.load(std::memory_order_relaxed);
              clipboard["images_with_text"] =
                  counts.images_with_text.load(std::memory_order_relaxed);
              clipboard["images_unrouted"] =
                  counts.images_unrouted.load(std::memory_order_relaxed);
              clipboard["images_dropped_too_large"] =
                  counts.images_dropped_too_large.load(
                      std::memory_order_relaxed);
              j["clipboard"] = std::move(clipboard);
            }

            // Telegram alerts run on their own thread. Report the same counters
            // the log lines use, so a chat that stopped accepting messages is
            // visible in the panel instead of only in the diagnostic log. An
            // unconfigured core still emits the object with enabled=false,
            // which is not the same as an old core that omits it.
            uvcpp_json telegram;
            telegram["enabled"] =
                deps.telegram && deps.telegram->started();
            telegram["chat_id"] = deps.telegram ? deps.telegram->chat_id() : "";
            telegram["bound"] = deps.telegram && deps.telegram->bound();
            telegram["binding"] = deps.telegram && deps.telegram->started() &&
                                  !deps.telegram->bound();
            telegram["access_requests"] =
                deps.telegram && deps.telegram->subscribes_access_requests();
            telegram["session_events"] =
                deps.telegram && deps.telegram->subscribes_session_events();
            telegram["alerts"] =
                deps.telegram && deps.telegram->subscribes_alerts();
            if (deps.telegram) {
              const notify::telegram_notifier::counters counters =
                  deps.telegram->snapshot();
              telegram["sent"] = counters.sent;
              telegram["failed"] = counters.failed;
              telegram["abandoned"] = counters.abandoned;
              telegram["commands"] = counters.commands;
              telegram["approved"] = counters.approved;
              telegram["denied"] = counters.denied;
              telegram["ignored"] = counters.ignored;
              telegram["events_sent"] = counters.events_sent;
              telegram["events_failed"] = counters.events_failed;
              telegram["events_dropped"] = counters.events_dropped;
              telegram["callbacks"] = counters.callbacks;
              telegram["callbacks_stale"] = counters.callbacks_stale;
            }
            j["telegram"] = std::move(telegram);

            const uint64_t now = now_ms();
            uvcpp_json list = uvcpp_json::array();
            for (const session_info& s : sessions) {
              uvcpp_json item;
              item["id"] = s.id;
              item["session"] = s.public_id;
              item["authenticated"] = s.authenticated;
              item["intent"] = s.intent;
              item["channels_declared"] = s.channels_declared;
              const channel_state channels =
                  channel_state_from_mask(s.channels);
              uvcpp_json channel_json;
              channel_json["video"] = channels.video;
              channel_json["audio"] = channels.audio;
              channel_json["input"] = channels.input;
              channel_json["clipboard"] = channels.clipboard;
              channel_json["files"] = channels.files;
              channel_json["chat"] = channels.chat;
              channel_json["terminal"] = channels.terminal;
              item["channels"] = std::move(channel_json);
              // What the viewer asked for before the host's own gates, and
              // the names it did not get. Without these two the row shows a
              // held-back terminal as "never asked", which is the wrong
              // conclusion when the host switch is off.
              const channel_state requested =
                  channel_state_from_mask(s.channels_requested);
              uvcpp_json requested_json;
              requested_json["video"] = requested.video;
              requested_json["audio"] = requested.audio;
              requested_json["input"] = requested.input;
              requested_json["clipboard"] = requested.clipboard;
              requested_json["files"] = requested.files;
              requested_json["chat"] = requested.chat;
              requested_json["terminal"] = requested.terminal;
              item["channels_requested"] = std::move(requested_json);
              uvcpp_json refused = uvcpp_json::array();
              if (s.channels_declared) {
                for (const std::string& name : protocol::channel_refused_names(
                         s.channels_requested, s.channels)) {
                  refused.push_back(name);
                }
              }
              item["channels_refused"] = std::move(refused);
              item["frames_sent"] = s.frames_sent;
              // Which low-delay stream this viewer is on, and its own bytes.
              // Two viewers with different decoders can be on different rungs
              // at the same time; `frames_sent` alone cannot tell them apart.
              item["stream_codec"] =
                  stream_choice_name(payload_stream_choice(s.stream_codec));
              item["stream_frames"] = s.stream_frames;
              item["stream_bytes"] = s.stream_bytes;
              // Bits per second over the host's last closed rate window, so a
              // viewer that just changed ladder step or codec is visible now
              // and not only as a lifetime byte total.
              if (const std::optional<uint32_t> kbps =
                      deps.registry->stream_kbps(s.id, now)) {
                item["stream_kbps"] = *kbps;
              }
              // Backpressure, per channel: `egress_drops` is the lifetime
              // count of video frames this viewer's transport refused to
              // queue, `backlog_bytes` the video bytes still waiting in a
              // bounded writer, and `control_backlog_bytes` the reliable
              // channel bytes (terminal, clipboard) held behind a full write
              // window. A viewer with a growing backlog and zero drops is
              // merely behind; drops mean frames were sacrificed, and a
              // control backlog means its input/clipboard replies are late.
              item["egress_drops"] = s.egress_drops;
              // Frames lost per minute over the supervisor's own ten-second
              // window. The panel used to derive this from its own polls, so
              // closing it threw the history away; the host now keeps it and
              // only reports it once two readings a second apart exist.
              if (const std::optional<uint32_t> rate =
                      deps.registry->drop_rate_per_min(s.id, now)) {
                item["drop_rate_per_min"] = *rate;
              }
              item["backlog_bytes"] = 0;
              item["control_backlog_bytes"] = 0;
              if (const std::shared_ptr<session_transport> transport =
                      s.transport.lock()) {
                item["backlog_bytes"] = transport->video_backlog_bytes();
                item["control_backlog_bytes"] =
                    transport->control_backlog_bytes();
                // Which carrier moves this session's control and file bytes,
                // and why it is not QUIC. This is the same decision
                // session_controller::start logs as `session transport=...`
                // and the fallback diagnostic, computed from the transport's
                // own report so the stats panel can name a QUIC session (or a
                // viewer that fell back) without reading the host console.
                // The decision is pure and depends only on the transport plus
                // the host's two QUIC door flags, so polling cannot drift it.
                const dataplane::decision plane = dataplane::choose(
                    {transport->data_carrier(), transport->data_carrier_path(),
                     transport->is_open()},
                    {deps.quic_available && deps.quic_available->load(),
                     deps.http3_available && deps.http3_available->load()});
                uvcpp_json carrier;
                carrier["label"] = plane.label;
                carrier["protocol"] = transport->data_carrier();
                carrier["path"] = transport->data_carrier_path();
                carrier["carrier"] =
                    plane.carrier_kind == dataplane::kind::quic
                        ? std::string("quic")
                        : std::string("fallback");
                if (!plane.reason.empty()) carrier["reason"] = plane.reason;
                item["transport"] = std::move(carrier);
              }
              item["input_events"] = s.input_events;
              // Milliseconds since this viewer's last injected event, so a
              // page that stopped sending during a drag is distinguishable
              // from a host that received the drag and stalled. 0 means the
              // viewer has not sent one yet (see input_events).
              item["input_age_ms"] =
                  s.last_input_event_ms > 0 && now > s.last_input_event_ms
                      ? now - s.last_input_event_ms
                      : 0;
              item["audio_packets"] = s.audio_packets;
              item["audio_bytes"] = s.audio_bytes;
              // Bits per second the audio channel carried over the host's last
              // closed rate window. The loopback gates silence, so a viewer
              // with a lifetime packet count and a zero here is open but
              // quiet; without this the panel could not tell that from a
              // channel that never carried anything.
              if (const std::optional<uint32_t> kbps =
                      deps.registry->audio_kbps(s.id, now)) {
                item["audio_kbps"] = *kbps;
              }
              item["first_frame_ms"] = s.first_frame_latency_ms;
              uvcpp_json viewer;
              viewer["paint_fps"] = s.viewer_paint_fps;
              viewer["dropped"] = s.viewer_dropped;
              viewer["rx_rate"] = s.viewer_rx_rate;
              viewer["rtt_ms"] = s.viewer_rtt_ms;
              // Frame acknowledgements: the newest capture sequence the
              // viewer has painted, and how many pictures the host sent that
              // it has not painted yet. The count comes from the pictures put
              // on the wire; the capture-sequence gap is not a queue length
              // (a 5 fps push on a 30 fps capture is five sequences apart with
              // nothing outstanding -- issue #509). `frame_ack=false` means
              // this client never acks, so neither field is a measurement and
              // both stay absent.
              viewer["frame_ack"] = s.frame_ack;
              if (s.frame_ack) {
                viewer["inflight_frames"] = s.unpainted_sent_frames;
              }
              if (s.frame_ack && s.viewer_ack_seq >= 0) {
                viewer["ack_seq"] = s.viewer_ack_seq;
                // The paint cadence the host measured, and the send window it
                // derives: a viewer painting once a second keeps one picture
                // outstanding instead of the three a 30 fps viewer gets
                // (issue #512).
                viewer["ack_interval_ms"] = s.viewer_ack_interval_ms;
                viewer["ack_window"] =
                    viewer_ack_window(s.viewer_ack_interval_ms,
                                      video_push_clock::kAckWindowFrames);
                viewer["ack_age_ms"] =
                    s.viewer_ack_ms > 0 && now > s.viewer_ack_ms
                        ? now - s.viewer_ack_ms
                        : 0;
              }
              viewer["age_ms"] =
                  s.viewer_stats_ms > 0 && now > s.viewer_stats_ms
                      ? now - s.viewer_stats_ms
                      : 0;
              item["viewer"] = std::move(viewer);
              list.push_back(std::move(item));
            }
            j["sessions"] = std::move(list);
            resp.set_header("Cache-Control", "no-store").json(j);
            resp.end();
          });

  // Per-session capability override (in memory). This is local-only: the
  // host user narrows or widens one live connection without changing the
  // default for future ones.
  app.post("/api/sessions/access",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* id_text = req.query("id");
             const std::string* policy = req.query("policy");
             const uint32_t id =
                 id_text != nullptr
                     ? static_cast<uint32_t>(
                           std::strtoul(id_text->c_str(), nullptr, 10))
                     : 0;
             if (policy == nullptr || !valid_access_policy(*policy)) {
               resp.status(400).json_str(
                   R"({"code":"invalid_access_policy"})");
               resp.end();
               return;
             }
             const uint32_t mask = capabilities_for_policy(*policy);
             if (!deps.registry || !deps.registry->set_capabilities(id, mask)) {
               resp.status(404).json_str(R"({"code":"no_such_session"})");
               resp.end();
               return;
             }
             uvcpp_json j;
             j["ok"] = true;
             j["id"] = id;
             j["policy"] = *policy;
             j["capabilities_mask"] = mask;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  // Disconnect one live viewer. Loopback only: this is the local host page's
  // session list, not a control a remote viewer may use on its peer. The
  // transport closes with the policy code and "kicked by host", which is what
  // the viewer sees and what the Telegram `closed` event carries as its reason.
  app.post("/api/sessions/kick",
           [deps](uvcpp_web_request& req, uvcpp_web_response& resp,
                  uvcpp_web_next) {
             if (!is_loopback_peer(req.peer_ip())) {
               resp.status(403).json_str(R"({"code":"loopback_only"})");
               resp.end();
               return;
             }
             const std::string* id_text = req.query("id");
             if (id_text == nullptr || id_text->empty()) {
               resp.status(400).json_str(R"({"code":"invalid_session_id"})");
               resp.end();
               return;
             }
             char* end = nullptr;
             const unsigned long parsed =
                 std::strtoul(id_text->c_str(), &end, 10);
             if (end == id_text->c_str() || *end != '\0' || parsed == 0 ||
                 parsed > (std::numeric_limits<uint32_t>::max)()) {
               resp.status(400).json_str(R"({"code":"invalid_session_id"})");
               resp.end();
               return;
             }
             const uint32_t id = static_cast<uint32_t>(parsed);
             const std::shared_ptr<session_info> session =
                 deps.registry ? deps.registry->find(id) : nullptr;
             if (!session || !session->controller) {
               resp.status(404).json_str(R"({"code":"no_such_session"})");
               resp.end();
               return;
             }
             diag().log(diag_level::info, "session.kick",
                        "host disconnected a viewer",
                        {{"id", std::to_string(id)},
                         {"session_id", session->public_id},
                         {"peer", session->peer_ip},
                         {"auth", session->authenticated ? "1" : "0"}});
             session->controller->kick();
             uvcpp_json j;
             j["ok"] = true;
             j["id"] = id;
             resp.set_header("Cache-Control", "no-store").json(j);
             resp.end();
           });

  if (!deps.serve_web) {
    app.get("/", [](uvcpp_web_request&, uvcpp_web_response& resp,
                    uvcpp_web_next) {
      uvcpp_json j;
      j["service"] = MOLINK_CORE_SERVICE;
      j["version"] = MOLINK_VERSION;
      j["health"] = "/healthz";
      j["session_endpoint"] = "/ws/session";
      resp.json(j);
      resp.end();
    });
  }
}

}  // namespace molink
