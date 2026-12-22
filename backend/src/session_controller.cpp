#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "session_controller.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <handle/uvcpp_timer.h>
#include <web/uvcpp_ws_connection.h>
#include <webapp/uvcpp_web_app.h>
#include <webapp/uvcpp_web_json.h>

#include "config.h"
#include "capture/frame_encode.h"
#include "diag_log.h"
#include "download_root.h"
#include "compression.h"
#include "capture/replay_policy.h"
#include "capture/stream_routing.h"
#include "capture/video_push.h"
#include "clipboard/clipboard_counters.h"
#include "clipboard/copy_claim.h"
#include "clipboard/files_claim.h"
#include "clipboard_pull.h"
#include "input/input_event.h"
#include "net/ip_allowlist.h"
#include "notify/session_events.h"
#if MOLINK_HAVE_WEBRTC
#include "webrtc/rtc_session.h"
#endif
#include "protocol/channel_set.h"
#include "protocol/frame_packet.h"
#include "protocol/hello_version.h"
#include "protocol/terminal_frame.h"
#include "platform/pty.h"
#include "terminal/terminal_service.h"
#include "service_control.h"
#include "session_auth.h"
#include "session_intent.h"
#include "session_preset.h"
#include "transport/dataplane.h"
#include "transport/switchable_transport.h"
#include "transport/tile_deflate.h"
#include "transport/video_send.h"
#include "transport/ws_transport.h"
#include "util.h"
#include "version.h"
#include "video_mode.h"
#include "viewer_capabilities.h"

namespace molink {
namespace {

using uvcpp::uvcpp_json;
using uvcpp::uvcpp_json_dump;

namespace {

/// How long one path's claim on a host copy keeps the *other* path quiet for
/// the same value. The watcher polls the platform every 0.8 s and, on X11,
/// needs a second round trip for the `text/html` half; the periodic poll reads
/// both in one go and can therefore read the same copy first. Two seconds
/// covers that hand-off and stays under the "a re-copy is a new copy" rule:
/// outside it the value is announced again.
constexpr uint64_t kClipboardSameCopyMs = 2000;

struct clipboard_sync_state {
  std::mutex mutex;
  std::atomic<bool> fetch_pending{false};
  std::atomic<bool> files_pending{false};
  /// The file list most recently announced (or written for a viewer). The
  /// platform generation names the copy: the periodic poll must not
  /// re-announce an unchanged clipboard every two minutes (a viewer
  /// downloading its own files back), while copying the same list again is a
  /// new copy and travels again (`clipboard/files_claim.h`).
  files_claim last_files{kClipboardSameCopyMs};
  /// Same guard for the periodic text poll, plus the rule that a picture
  /// announce also claims its copy's text: one host copy is announced once no
  /// matter how many paths noticed it (issue #670, `clipboard/copy_claim.h`).
  copy_claim last_text{kClipboardSameCopyMs};
  /// The value this host itself just wrote to the local clipboard, and when.
  /// This is the only thing a *local* watcher event is compared against: an
  /// immediate read-back of our own write is an echo, but the same text
  /// copied again by the user later (even one second later) is a new copy and
  /// must travel. Never used as "content unchanged, do not send".
  std::string written_text_key;
  uint64_t written_text_ms = 0;
};

clipboard_sync_state g_clipboard_sync;

/// A local clipboard write whose read-back still counts as an echo. The
/// platform watcher polls every 0.4-0.8 s, so two seconds comfortably covers
/// our own write without swallowing a genuine re-copy.
constexpr uint64_t kClipboardWriteEchoMs = 2000;

void clipboard_note_local_write(const std::string& key) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  g_clipboard_sync.written_text_key = key;
  g_clipboard_sync.written_text_ms = now_ms();
}

/// True once for the read-back of the value this host just wrote.
bool clipboard_take_local_write_echo(const std::string& key) {
  if (key.empty()) return false;
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  if (g_clipboard_sync.written_text_key != key) return false;
  const uint64_t at = g_clipboard_sync.written_text_ms;
  const uint64_t now = now_ms();
  // A clock that moved backwards keeps the entry (same rule as the echo
  // table): it is not proof that the write is old.
  if (now >= at && now - at >= kClipboardWriteEchoMs) {
    g_clipboard_sync.written_text_key.clear();
    return false;
  }
  g_clipboard_sync.written_text_key.clear();
  return true;
}

/// Echo/dedup entries keyed by session. A host-wide hash set dropped viewer
/// B's genuine copy when viewer A had just copied the same text, and could
/// suppress a value that was only ever delivered to A.
clipboard_echo_table g_clipboard_echoes;

/// One clipboard-pull range is at most this many bytes. The viewer uses the
/// same size, so a normal download is one packet per request.
constexpr uint64_t kClipboardPullChunkBytes = 256ull * 1024;
// Entries are metadata, so a larger file costs a few bytes here. The first
// files that fit the byte caps are announced; `clipboard_offer_batches()`
// splits the list into messages of kClipboardPullMaxFiles descriptors each.
constexpr uint64_t kClipboardPullMaxFileBytes = 1ull * 1024 * 1024 * 1024 * 1024;
constexpr uint64_t kClipboardPullMaxTotalBytes =
    4ull * 1024 * 1024 * 1024 * 1024;

/// Groups one list into `clipboard-sync.files` messages. The viewer accumulates
/// batches that share `batch`, so a selection over 64 entries still arrives as
/// one clipboard action instead of losing everything past the first message.
std::atomic<uint64_t> g_clipboard_batch_serial{0};

std::string clipboard_files_signature(
    const std::vector<clipboard_file>& files) {
  std::string signature;
  for (const clipboard_file& file : files) {
    // Keep the historical path-only key for real files: clipboard_mark_files_written
    // records just the paths, and changing the key would defeat echo
    // suppression. A virtual entry has no path, so name/size/generation are
    // what makes two data-object offers distinguishable.
    if (!file.path.empty()) {
      signature += file.path;
    } else {
      signature += "@stream:";
      signature += file.name;
      signature += ':';
      signature += std::to_string(file.size);
      signature += ':';
      signature += std::to_string(file.stream_id);
    }
    signature += '\n';
  }
  return signature;
}

/// True when this exact file list is a new copy for the watcher or the poll.
/// `generation` is the platform change counter for the copy; the rules live in
/// `clipboard/files_claim.h` so they are unit tested on every OS.
bool clipboard_take_files_signature(const std::string& signature,
                                    uint64_t generation = 0) {
  if (signature.empty()) return false;
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  return g_clipboard_sync.last_files.take(signature, now_ms(), generation);
}

/// The file list most recently claimed holds this signature: the periodic
/// poll lets the path that claimed it announce, the same way the text poll
/// stands down for `clipboard_same_as_last_text`.
bool clipboard_same_as_last_files(const std::string& signature) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  return g_clipboard_sync.last_files.same(signature);
}

/// Record the platform counter of the file list the host just wrote, so a
/// later copy of the same paths (new counter) is announced again while the
/// write itself is not echoed back.
void clipboard_note_files_generation(
    const std::shared_ptr<clipboard_service>& clipboard) {
  if (!clipboard) return;
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  g_clipboard_sync.last_files.note_generation(clipboard->content_generation());
}

/// The clipboard now holds text (or nothing). A later copy of the same files
/// is a new action and must be announced again.
void clipboard_reset_files_signature() {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  g_clipboard_sync.last_files.reset();
}

/// Remembers files the host just materialised for a viewer so the clipboard
/// watcher does not publish them straight back to that viewer. Other viewers
/// remain eligible; the route decides who is active.
void clipboard_mark_files_written(uint32_t session_id,
                                  const std::vector<std::string>& paths) {
  std::vector<clipboard_file> files;
  files.reserve(paths.size());
  for (const std::string& path : paths) {
    if (path.empty()) continue;
    clipboard_file file;
    file.path = path;
    files.push_back(std::move(file));
  }
  const std::string signature = clipboard_files_signature(files);
  if (signature.empty()) return;
  clipboard_take_files_signature(signature);
  g_clipboard_echoes.remember(session_id, clipboard_files_key(signature),
                              clipboard_echo_direction::received, now_ms());
}

std::string clipboard_hash(const std::string& text) {
  uint32_t hash = 2166136261u;
  for (unsigned char byte : text) {
    hash ^= byte;
    hash *= 16777619u;
  }
  char buffer[9] = {};
  std::snprintf(buffer, sizeof(buffer), "%08x", hash);
  return buffer;
}

/// The periodic text poll should not re-announce a value the watcher (or a
/// connect/switch sync) already processed.
bool clipboard_same_as_last_text(const std::string& key) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  return g_clipboard_sync.last_text.same(key);
}

void clipboard_note_last_text(std::string key) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  g_clipboard_sync.last_text.note_snapshot(std::move(key));
}

/// Claim one host copy for the image announce: the message that carries the
/// picture also carries this text, so the plain text event the backend reports
/// for the same selection is that same copy. Marking it here is what stops the
/// follow-up message from clearing the picture at the receiver.
void clipboard_claim_text_with_image(const std::string& key,
                                     uint64_t generation) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  g_clipboard_sync.last_text.note_with_image(key, now_ms(), generation);
}

/// Claim one host copy for `watch` (the platform watcher) or `poll` (the
/// periodic safety net). True when this path should announce it.
///
/// Both paths read the same clipboard, so one copy can be seen twice: the poll
/// reads text and html in one request and can win against the watcher, which
/// reports the change later and needs a second round trip for the fragment.
/// The first claimer announces; the other path stays quiet for the same copy.
/// `generation` is the platform change counter for the copy; when both paths
/// report the same non-zero generation the watcher stands down however late it
/// arrives, so a slow reader does not re-announce the copy the poll sent.
/// The rules themselves live in `clipboard/copy_claim.h` so they are unit
/// tested on every OS.
bool clipboard_claim_host_copy(const std::string& key, bool watch,
                               uint64_t generation) {
  std::lock_guard<std::mutex> lock(g_clipboard_sync.mutex);
  const uint64_t now = now_ms();
  return g_clipboard_sync.last_text.take(
      key, watch ? copy_source::watch : copy_source::poll, now, generation);
}

/// Reads the host clipboard's `text/html` flavour that belongs to `text`.
///
/// The watch and poll paths learn the plain text first; X11 delivers the html
/// half on a second round trip. `done` gets an empty string when the backend
/// has no rich text, when the value is over the cap, or when the owner changed
/// between the two reads -- an html fragment must never describe a different
/// copy than the text it travels with. Callers send the plain text either way.
void request_matching_html(const std::shared_ptr<clipboard_service>& clipboard,
                           std::string text,
                           std::function<void(std::string)> done) {
  if (!clipboard || !clipboard->supports_rich_text()) {
    done(std::string());
    return;
  }
  clipboard->request_rich_text(
      [text = std::move(text), done = std::move(done)](
          clipboard_rich_text value) mutable {
        if (value.text != text || value.html.empty() ||
            value.html.size() > kMaxClipboardHtmlBytes) {
          done(std::string());
          return;
        }
        done(std::move(value.html));
      });
}

/// The text of the copy an image announce is publishing, read on this thread.
///
/// A picture copied out of a document publishes the text on the same
/// selection, and the message that carries the picture carries that text too
/// so the receiver writes both formats in one go. The backends answer
/// asynchronously on their own thread, so a caller that just fires a request
/// and keeps going sends an empty string (that is how the picture announce
/// used to lose the text half). Waiting here is the same thing `watch_text`
/// already does for its own round trip.
std::string read_clipboard_text_blocking(clipboard_service& clipboard,
                                         std::chrono::milliseconds budget) {
  auto promise = std::make_shared<std::promise<std::string>>();
  std::future<std::string> future = promise->get_future();
  clipboard.request_text([promise](std::string value) {
    try {
      promise->set_value(std::move(value));
    } catch (...) {
      // Already satisfied or abandoned; nothing to do.
    }
  });
  if (future.wait_for(budget) != std::future_status::ready) return {};
  return future.get();
}

/// One `clipboard.owner` line. Only the source and the boolean are logged;
/// the clipboard content never is.
void log_clipboard_owner(clipboard_owner owner, const char* direction) {
  const bool self = owner == clipboard_owner::self;
  diag().log(diag_level::info, "clipboard.owner", std::string(),
             {{"self", self ? "1" : "0"},
              {"source", clipboard_owner_name(owner)},
              {"direction", direction}});
}

std::vector<clipboard_route_session> clipboard_route_view(
    const std::vector<session_info>& sessions) {
  std::vector<clipboard_route_session> out;
  out.reserve(sessions.size());
  for (const session_info& session : sessions) {
    clipboard_route_session route;
    route.id = session.id;
    route.authenticated = session.authenticated;
    route.connected = !session.transport.expired();
    route.foreground_ms = session.foreground_hint_ms;
    route.last_input_ms = session.last_input_ms;
    route.connected_ms = session.connected_ms;
    route.clipboard_channel = protocol::channel_enabled(
        session.channels, protocol::session_channel::clipboard);
    out.push_back(route);
  }
  return out;
}

bool clipboard_allow_broadcast(const std::shared_ptr<auth_state>& auth) {
  return auth && auth->settings().allow_sync_between_sessions;
}

clipboard_route clipboard_active_route(
    const std::shared_ptr<session_registry>& registry, bool allow_broadcast) {
  if (!registry) return {};
  return select_clipboard_targets(
      clipboard_route_view(registry->snapshot()), now_ms(),
      kClipboardInputActiveMs, allow_broadcast);
}

void log_clipboard_route(const clipboard_route& route, const char* direction,
                         const std::string& extra_key,
                         const std::string& extra_value) {
  std::vector<diag_field> fields;
  fields.push_back({"direction", direction});
  fields.push_back({"active", std::to_string(route.active)});
  fields.push_back({"targets", std::to_string(route.targets.size())});
  fields.push_back({"reason", clipboard_route_reason_name(route.reason)});
  if (route.targets.empty()) fields.push_back({"delivered", "0"});
  if (!extra_key.empty()) fields.push_back({extra_key, extra_value});
  diag().log(diag_level::info, "clipboard.route", std::string(),
             std::move(fields));
}

/// Wire shape of one monitor in `welcome.displays` and in the `display`
/// broadcast that announces a hotplug/resize/rotate change.
uvcpp_json display_json(const display_info& display) {
  uvcpp_json item;
  item["index"] = display.index;
  item["name"] = display.name;
  item["x"] = display.x;
  item["y"] = display.y;
  item["width"] = display.width;
  item["height"] = display.height;
  item["scale"] = display.scale;
  item["primary"] = display.primary;
  return item;
}

/// Wire shape of the `display` message: the capture target and the whole
/// monitor list, so a viewer that missed an earlier change still ends up with
/// the current layout. `reason` is "switch" for a target chosen by a viewer,
/// or the hotplug/resize/rotate name when the capture backend noticed it.
uvcpp_json display_change_json(int index, int width, int height, double scale,
                               bool primary,
                               const std::vector<display_info>& displays,
                               const char* reason) {
  uvcpp_json message;
  message["type"] = "display";
  message["index"] = index;
  message["width"] = width;
  message["height"] = height;
  message["scale"] = scale;
  message["primary"] = primary;
  message["reason"] = reason;
  message["displays"] = uvcpp_json::array();
  for (const display_info& item : displays) {
    message["displays"].push_back(display_json(item));
  }
  return message;
}

/// Adapts one session transport to the port-forward host. Worker threads call
/// send_text/send_data, so everything is hopped onto the app loop where the
/// transport lives. Control messages and bytes share the file channel, which
/// keeps `forward-open` ahead of the first `forward_data` even on transports
/// with independent channels.
class session_forward_link final : public port_forward_link {
 public:
  session_forward_link(std::weak_ptr<session_transport> transport,
                       std::function<void(std::function<void()>)> post)
      : transport_(std::move(transport)), post_(std::move(post)) {}

  /// Relay workers call this from their own threads, so it must never touch
  /// the loop-affine transport. on_close() latches the flag through
  /// mark_closed().
  bool is_open() const override { return open_.load(); }

  void mark_closed() override { open_.store(false); }

  bool send_text(const std::string& text) override {
    if (!open_.load()) return false;
    auto transport = transport_.lock();
    if (!transport) return false;
    if (post_) {
      post_([transport, text] {
        if (transport->is_open()) {
          transport->send_text(transport_channel::file, text);
        }
      });
      return true;
    }
    return transport->send_text(transport_channel::file, text);
  }

  bool send_data(uint16_t stream, const uint8_t* data,
                 std::size_t len) override {
    if (!open_.load()) return false;
    auto transport = transport_.lock();
    if (!transport) return false;
    const std::vector<uint8_t> payload =
        encode_port_forward_payload(stream, data, len);
    std::vector<uint8_t> packet;
    std::string error;
    if (!protocol::encode_packet_into(
            packet, static_cast<uint8_t>(protocol::packet_type::forward_data),
            0, 0, 0, 0, payload.data(), payload.size(), error)) {
      return false;
    }
    if (post_) {
      post_([transport, packet = std::move(packet)] {
        if (transport->is_open()) {
          transport->send_binary(transport_channel::file, packet.data(),
                                 packet.size());
        }
      });
      return true;
    }
    return transport->send_binary(transport_channel::file, packet.data(),
                                  packet.size());
  }

 private:
  std::weak_ptr<session_transport> transport_;
  std::function<void(std::function<void()>)> post_;
  std::atomic<bool> open_{true};
};

}  // namespace

uint64_t epoch_us() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<microseconds>(system_clock::now().time_since_epoch())
          .count());
}

/// A display mode change resets the driver and the desktop duplication. A
/// burst of requests (someone clicking through the resolution menu) can leave
/// the adapter in a bad state, so the host answers at most one change per
/// couple of seconds. The display is shared by every session.
constexpr uint64_t kDisplayModeCooldownMs = 2000;
std::atomic<uint64_t> g_last_display_mode_ms{0};

const char* codec_name(uint8_t codec) {
  switch (static_cast<protocol::codec>(codec)) {
    case protocol::codec::deflate_bgra:
      return "deflate-bgra";
    case protocol::codec::rgb24:
      return "rgb24";
    case protocol::codec::rgb565:
      return "rgb565";
    case protocol::codec::deflate_rgb24:
      return "deflate-rgb24";
    case protocol::codec::deflate_rgb565:
      return "deflate-rgb565";
    case protocol::codec::png:
      return "png";
    case protocol::codec::h264:
      return "h264";
    case protocol::codec::av1:
      return "av1";
    case protocol::codec::bgra:
    default:
      return "bgra";
  }
}

std::string string_field(const uvcpp_json& j, const char* key) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_string()) return std::string();
  return it->get<std::string>();
}

void send_json(session_transport* transport, const uvcpp_json& j) {
  if (transport == nullptr || !transport->is_open()) return;
  const std::string body = uvcpp_json_dump(j);
  transport->send_text(transport_channel::control, body);
}

void send_error(session_transport* transport, const char* code,
                const std::string& message) {
  // Every error handed to a viewer is also a host-side diagnostic. `err_code`
  // rather than `code` keeps the redactor from mistaking a machine error name
  // for a verification code.
  std::vector<diag_field> fields;
  fields.push_back({"err_code", code});
  if (transport != nullptr) {
    fields.push_back({"peer", transport->peer_ip()});
    fields.push_back({"proto", transport->name()});
  }
  diag().log(diag_level::error, "session.error", message, fields);
  uvcpp_json j;
  j["type"] = "error";
  j["code"] = code;
  j["message"] = message;
  send_json(transport, j);
}

/// An acknowledgement older than this stops counting: a viewer that closed its
/// lid or stopped painting must not pin the clock, and must not be held off by
/// the send window either.
constexpr uint64_t kViewerAckStaleMs = 3000;

constexpr capability kAllCapabilities[] = {
    capability::screen,          capability::input,
    capability::clipboard_read,  capability::clipboard_write,
    capability::files_read,      capability::files_write,
    capability::audio,           capability::chat,
    capability::logs,            capability::restart,
};

/// Capability mask as the additive booleans the welcome and the toolbar read.
uvcpp_json capabilities_json(uint32_t mask) {
  uvcpp_json out;
  for (capability value : kAllCapabilities) {
    out[capability_name(value)] = has_capability(mask, value);
  }
  return out;
}

/// Refuses a control message and names the missing capability. This is an
/// explicit `forbidden` rather than a silent drop: a narrowed viewer must be
/// able to tell "the host ignored me" from "the host does not allow that".
void send_forbidden(session_transport* transport, capability value) {
  send_error(transport, "forbidden",
             std::string("this session is not allowed to use ") +
                 capability_name(value));
}

/// Tells the viewer that a frame was dropped by the host's local send queue.
/// This is deliberately not an `error`: the path is healthy and the host is
/// already rebuilding the reference chain, so the client must not report a
/// session error or fall back from P2P on it.
void send_stream_gap(session_transport* transport) {  uvcpp_json j;
  j["type"] = "stream-gap";
  j["reason"] = "backpressure";
  send_json(transport, j);
}

void send_pong(session_transport* transport, const uvcpp_json& request) {
  uvcpp_json j;
  j["type"] = "pong";
  const auto it = request.find("t");
  if (it != request.end() && it->is_number()) j["t"] = *it;
  j["server_ms"] = now_ms();
  send_json(transport, j);
}

/// Ask a viewer that sends no frame acknowledgements whether it is keeping up:
/// a small `ping` whose `pong` comes back after the queue in front of the
/// viewer. One probe is outstanding at a time, at most one per
/// kLinkProbeIntervalMs; a probe left unanswered for kLinkProbeStaleMs is
/// dropped, so a client that ignores pings (or has stopped reading entirely)
/// is never probed forever.
void maybe_send_link_probe(session_transport* transport, session_info& live,
                           uint64_t now_ms) {
  if (live.link_probe_ms != 0) {
    if (now_ms < live.link_probe_ms + kLinkProbeStaleMs) return;
    live.link_probe_ms = 0;
  }
  if (!link_probe_due(live.link_probe_last_ms, now_ms)) return;
  uvcpp_json j;
  j["type"] = "ping";
  live.link_probe_stamp = static_cast<double>(now_ms);
  j["t"] = live.link_probe_stamp;
  send_json(transport, j);
  live.link_probe_ms = now_ms != 0 ? now_ms : 1;
  live.link_probe_last_ms = now_ms;
}

bool number_field(const uvcpp_json& j, const char* key, double& out) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_number()) return false;
  out = it->get<double>();
  return true;
}

bool bool_field(const uvcpp_json& j, const char* key, bool fallback) {
  const auto it = j.find(key);
  if (it == j.end() || !it->is_boolean()) return fallback;
  return it->get<bool>();
}

/// Read the channel list a hello asks for: `capabilities.channels` whenever
/// that object carries one, otherwise the flat `hello.channels`. A value that
/// is not an array of names is ignored exactly like an unknown field, so the
/// session keeps the legacy all-channels default.
protocol::channel_declaration read_hello_channels(const uvcpp_json& j) {
  std::vector<std::string> names;
  bool present = false;
  unsigned int skipped = 0;  // entries that were not strings
  const auto take = [&](const uvcpp_json& owner) {
    const auto it = owner.find("channels");
    if (it == owner.end() || !it->is_array()) return false;
    present = true;
    for (const uvcpp_json& value : *it) {
      if (value.is_string()) {
        names.push_back(value.get<std::string>());
      } else {
        ++skipped;
      }
    }
    return true;
  };
  bool from_object = false;
  if (const auto it = j.find("capabilities");
      it != j.end() && it->is_object()) {
    from_object = take(*it);
  }
  if (!from_object) take(j);
  protocol::channel_declaration out =
      protocol::read_channel_names(present, names);
  out.unknown += skipped;
  return out;
}

/// A normalized pointer coordinate as a stable log field. Five decimals is
/// the precision the wire uses, so a diagnostic line can be compared with
/// what the viewer logged.
std::string coord_field(double value) {
  char text[24];
  std::snprintf(text, sizeof text, "%.5f", value);
  return text;
}

/// `MOLINK_CLIPBOARD_STREAM=0` is the kill switch for the virtual-file path:
/// even a viewer that advertises the capability falls back to the eager
/// upload, without needing another build.
bool clipboard_stream_capable(const uvcpp_json& j) {
  const char* env = std::getenv("MOLINK_CLIPBOARD_STREAM");
  if (env != nullptr && std::string(env) == "0") return false;
  // The same reader as hello, so a `capabilities.clipboard.stream` in an
  // access request is understood the same way.
  return read_viewer_capabilities(j).clipboard_stream;
}

/// Publish a host clipboard file list to every authenticated viewer.
///
/// One list is sent in two shapes:
///  * `clipboard-sync.files` names the files with a session-scoped 1-based id.
///    New viewers pull the bytes with `clipboard-pull` and never see a host
///    path; this is the path that works through nested RDP.
///  * the older `clipboard/files` message keeps the files panel (and older
///    clients) working, and is the fallback for a plain browser page that
///    cannot write the local clipboard.
///
/// The signature is checked first so a list this machine just wrote for a
/// viewer (or already published) does not echo back.
void send_clipboard_files_to(
    const std::shared_ptr<session_registry>& registry, const session_info& peer,
    const std::vector<clipboard_file>& files, bool nested_rdp) {
  if (!peer.authenticated) return;
  // Hold the transport for the whole message: the record only carries a weak
  // view, and teardown may have dropped it between the snapshot and here.
  std::shared_ptr<session_transport> transport = peer.transport.lock();
  if (!transport) return;

  // Count entries are batched, not dropped: the byte caps still end the
  // prefix, and the viewer learns how many were left out. The host records a
  // warning so a copy that lost files leaves a trace.
  std::size_t advertised = 0;
  uint64_t total = 0;
  for (const clipboard_file& file : files) {
    if (file.size > kClipboardPullMaxFileBytes) break;
    if (total + file.size > kClipboardPullMaxTotalBytes) break;
    total += file.size;
    ++advertised;
  }
  const std::size_t omitted = files.size() - advertised;
  // `ole` means the bytes are behind the inner RDP client's FileContents
  // streams; `hdrop` means an ordinary local path copy (CF_HDROP on Windows).
  const char* source = "hdrop";
  for (const clipboard_file& file : files) {
    if (file.stream_id != 0) {
      source = "ole";
      break;
    }
  }
  {
    std::vector<diag_field> fields;
    fields.push_back({"peer", peer.peer_ip});
    fields.push_back({"files", std::to_string(files.size())});
    fields.push_back({"bytes", std::to_string(total)});
    fields.push_back({"source", source});
    fields.push_back({"nested_rdp", nested_rdp ? "1" : "0"});
    if (omitted > 0) fields.push_back({"omitted", std::to_string(omitted)});
    diag().log(diag_level::info, "clipboard.announce", std::string(), fields);
  }
  if (omitted > 0) {
    diag().log(diag_level::warn, "clipboard.announce.truncated",
               "clipboard file list hit the pull byte caps",
               {{"peer", peer.peer_ip},
                {"files", std::to_string(files.size())},
                {"advertised", std::to_string(advertised)},
                {"omitted", std::to_string(omitted)},
                {"max_files", std::to_string(kClipboardPullMaxFiles)},
                {"max_file_bytes",
                 std::to_string(kClipboardPullMaxFileBytes)}});
  }
  // A host absolute path names the user, their home and often the project.
  // Only a peer on this machine (the local page, the native shell) may see
  // it; a remote viewer works from the id channel or the file panel.
  const bool expose_paths = clipboard_peer_may_see_paths(peer.peer_ip);
  uvcpp_json legacy_list = uvcpp_json::array();
  for (const clipboard_file& file : files) {
    uvcpp_json legacy;
    legacy["name"] = file.name;
    legacy["size"] = file.size;
    if (file.is_dir) legacy["is_dir"] = true;
    if (!file.rel.empty() && file.rel != file.name) legacy["rel"] = file.rel;
    if (expose_paths) legacy["path"] = file.path;
    legacy_list.push_back(std::move(legacy));
  }

  if (peer.clipboard_pull) {
    // Only a client that advertised clipboard_pull gets the id list. An
    // older client's `clipboard-sync` handler writes `text` unconditionally,
    // so a files-only message would clear its text clipboard.
    std::vector<clipboard_offer_entry> offers;
    offers.reserve(advertised);
    uvcpp_json pull_list = uvcpp_json::array();
    for (std::size_t i = 0; i < advertised; ++i) {
      clipboard_offer_entry offer;
      offer.id = static_cast<uint32_t>(i + 1);
      offer.name = files[i].name;
      offer.rel = clipboard_file_relative(files[i]);
      offer.size = files[i].size;
      offer.is_dir = files[i].is_dir;
      offers.push_back(std::move(offer));

      uvcpp_json item;
      item["id"] = static_cast<uint64_t>(i + 1);
      item["name"] = files[i].name;
      item["size"] = files[i].size;
      if (files[i].is_dir) item["is_dir"] = true;
      if (!files[i].rel.empty() && files[i].rel != files[i].name) {
        item["rel"] = files[i].rel;
      }
      // Kept for the loopback browser fallback (the files panel downloads by
      // path); a remote viewer never receives a host absolute path.
      if (expose_paths) item["path"] = files[i].path;
      pull_list.push_back(std::move(item));
    }
    registry->set_clipboard_offer(peer.id, offers, nested_rdp);
    // The registry stores the whole selection; the wire is split so no single
    // message grows with a large folder tree. `batch` plus the two indices
    // let a current viewer accumulate the pieces into one selection. An older
    // viewer ignores the fields and sees the first batch, exactly as before
    // (its own 8-file cap already discarded the rest).
    const std::vector<clipboard_offer_batch> batches =
        clipboard_offer_batches(advertised, kClipboardPullMaxFiles);
    const std::string batch_token =
        "b" + std::to_string(++g_clipboard_batch_serial);
    for (const clipboard_offer_batch& batch : batches) {
      uvcpp_json out;
      out["type"] = "clipboard-sync";
      uvcpp_json batch_list = uvcpp_json::array();
      for (std::size_t i = batch.begin; i < batch.end; ++i) {
        batch_list.push_back(pull_list[i]);
      }
      out["files"] = std::move(batch_list);
      if (nested_rdp) out["nested_rdp"] = true;
      if (batches.size() > 1) {
        out["batch"] = batch_token;
        out["batch_index"] = static_cast<uint64_t>(&batch - batches.data());
        out["batch_count"] = static_cast<uint64_t>(batches.size());
      }
      // One total, reported on the last piece so a viewer that accumulates
      // does not add it once per batch.
      if (omitted > 0 && batch.end == advertised) {
        out["omitted"] = static_cast<uint64_t>(omitted);
      }
      send_json(transport.get(), out);
    }
  }

  uvcpp_json legacy_out;
  legacy_out["type"] = "clipboard";
  legacy_out["action"] = "files";
  legacy_out["files"] = legacy_list;
  send_json(transport.get(), legacy_out);
}

/// One host text copy, fanned out to the viewers that should get it.
///
/// Two paths reach here: the clipboard watcher (the normal one) and the
/// periodic poll that exists for a backend whose watcher missed a change.
/// Both go through this function so a host copy is one event with one
/// `clipboard.announce` line and one set of counters, no matter which path
/// noticed it. `source` names the path ("watch" or "poll") for the log.
void deliver_host_text(const std::shared_ptr<session_registry>& registry,
                       const std::function<void(std::function<void()>)>& post,
                       std::string text, std::string html, std::string hash,
                       std::string key, std::string device,
                       const std::shared_ptr<auth_state>& auth,
                       const char* source, bool respect_delivered_echo = false) {
  if (!registry) return;
  auto deliver = [registry, text = std::move(text), html = std::move(html),
                  hash = std::move(hash), key = std::move(key),
                  device = std::move(device), auth, source,
                  respect_delivered_echo] {
    const clipboard_route route =
        clipboard_active_route(registry, clipboard_allow_broadcast(auth));
    log_clipboard_route(route, "local", "kind", "text");
    std::size_t sent = 0;
    for (uint32_t id : route.targets) {
      const std::shared_ptr<session_info> live = registry->find(id);
      if (!live || !live->authenticated) continue;
      const std::shared_ptr<session_transport> transport =
          live->transport.lock();
      if (!transport) continue;
      const uint64_t now = now_ms();
      if (respect_delivered_echo &&
          g_clipboard_echoes.suppress(id, key, now)) {
        continue;
      }
      g_clipboard_echoes.remember(id, key,
                                  clipboard_echo_direction::delivered, now);
      ++sent;
      uvcpp_json out;
      out["type"] = "clipboard-sync";
      out["text"] = text;
      out["hash"] = hash;
      out["chain"] = device;
      // The host copy's formatting, when the owner published it.
      if (!html.empty()) out["html"] = html;
      send_json(transport.get(), out);
    }
    // One host copy, and the answers a panel can use: did it carry formatting,
    // and was there anyone to carry it to? Counted per copy, not per viewer —
    // a broadcast to three viewers is still one copy — and only after the
    // fan-out, so `unrouted` means what it says: no live viewer took it.
    clipboard_sync_counters& counters = clipboard_counters();
    counters.announced.fetch_add(1, std::memory_order_relaxed);
    if (!html.empty()) {
      counters.announced_rich.fetch_add(1, std::memory_order_relaxed);
    }
    if (sent == 0) {
      counters.announced_unrouted.fetch_add(1, std::memory_order_relaxed);
    }
    // Bytes and viewer count only: never the text itself.
    diag().log(diag_level::info, "clipboard.announce", "host text copied",
               {{"bytes", std::to_string(text.size())},
                {"html_bytes", std::to_string(html.size())},
                {"viewers", std::to_string(sent)},
                {"active", std::to_string(route.active)},
                {"source", source},
                {"reason", clipboard_route_reason_name(route.reason)}});
  };
  if (post) {
    post(std::move(deliver));
  } else {
    deliver();
  }
}

/// The watcher path: the plain text is in hand, its `text/html` half still has
/// to be read back from the owner before the copy can go out.
void publish_host_text(const std::shared_ptr<session_registry>& registry,
                       const std::function<void(std::function<void()>)>& post,
                       const std::shared_ptr<clipboard_service>& clipboard,
                       std::string text, std::string hash, std::string key,
                       std::string device,
                       const std::shared_ptr<auth_state>& auth) {
  // `request_matching_html` gets one copy of the text and the callback carries
  // the other: the html read is only accepted when the owner still holds this
  // text. Passing the same `text` to both would let the argument evaluation
  // order move it away before the copy is made, and every host copy would lose
  // its formatting (0.12.348).
  std::string expected = text;
  request_matching_html(
      clipboard, std::move(text),
      [registry, post, expected = std::move(expected), hash = std::move(hash),
       key = std::move(key), device = std::move(device), auth](
          std::string html) mutable {
        deliver_host_text(registry, post, std::move(expected), std::move(html),
                          std::move(hash), std::move(key), std::move(device),
                          auth, "watch");
      });
}

void publish_clipboard_files(
    const std::shared_ptr<session_registry>& registry,
    const std::function<void(std::function<void()>)>& post,
    std::vector<clipboard_file> files, bool nested_rdp,
    bool allow_broadcast, uint64_t generation = 0,
    bool respect_delivered_echo = false) {
  files.erase(std::remove_if(files.begin(), files.end(),
                             [](const clipboard_file& file) {
                               return !clipboard_file_is_announceable(file);
                             }),
              files.end());
  if (files.empty()) return;
  const std::string signature = clipboard_files_signature(files);
  if (!clipboard_take_files_signature(signature, generation)) return;
  const std::string echo_key = clipboard_files_key(signature);

  auto deliver = [registry, files = std::move(files), nested_rdp, echo_key,
                  allow_broadcast, respect_delivered_echo] {
    const clipboard_route route =
        clipboard_active_route(registry, allow_broadcast);
    log_clipboard_route(route, "local", "kind", "files");
    for (uint32_t id : route.targets) {
      const std::shared_ptr<session_info> peer = registry->find(id);
      if (!peer || !peer->authenticated) continue;
      // send_clipboard_files_to() locks the transport itself; no raw pointer
      // is carried across this loop.
      const uint64_t now = now_ms();
      // The watcher's host copy is a new event even when the viewer already
      // received the same paths (a re-copy inside the echo TTL); the periodic
      // poll is the safety net and skips a list this viewer already has.
      if (respect_delivered_echo &&
          g_clipboard_echoes.suppress(id, echo_key, now)) {
        std::vector<diag_field> fields;
        fields.push_back({"target", std::to_string(id)});
        fields.push_back({"direction", "echo"});
        fields.push_back({"kind", "files"});
        diag().log(diag_level::debug, "clipboard.announce", std::string(),
                   std::move(fields));
        continue;
      }
      g_clipboard_echoes.remember(id, echo_key,
                                  clipboard_echo_direction::delivered, now);
      send_clipboard_files_to(registry, *peer, files, nested_rdp);
    }
  };
  if (post) {
    post(std::move(deliver));
  } else {
    deliver();
  }
}

/// Publish one host clipboard image to the viewers that can pull it.
///
/// The image is a virtual file: `clipboard-sync.files` names it, `image` says
/// which entry it is, and the PNG bytes are served by `clipboard-pull` from
/// the snapshot kept with the offer. A word processor copy also carries text,
/// and the same message then contains both formats so the receiver can write
/// them together instead of the later one clearing the earlier one.
void publish_clipboard_image(
    const std::shared_ptr<session_registry>& registry,
    const std::function<void(std::function<void()>)>& post,
    std::shared_ptr<const std::vector<uint8_t>> png, std::string text,
    const std::string& chain,
    const std::shared_ptr<auth_state>& auth, bool nested_rdp,
    uint64_t generation) {
  if (!registry || !png || png->empty()) return;
  if (png->size() > kClipboardImageMaxBytes) {
    clipboard_counters().images_dropped_too_large.fetch_add(
        1, std::memory_order_relaxed);
    diag().log(diag_level::warn, "clipboard.image", std::string(),
               {{"too_large", "1"},
                {"bytes", std::to_string(png->size())}});
    return;
  }
  if (text.size() > 192 * 1024) text.resize(192 * 1024);
  const std::string image_hash = clipboard_image_hash(*png);
  std::string text_hash;
  std::string text_key;
  if (!text.empty()) {
    text_hash = clipboard_hash(text);
    text_key = clipboard_text_key(text_hash, text.size());
    // The image message carries the text too; stop the text watcher's own
    // copy of the same value from being announced as a text-only follow-up,
    // which would clear the image at the receiver.
    clipboard_claim_text_with_image(text_key, generation);
  }
  const uint64_t size = png->size();

  auto deliver = [registry, png = std::move(png), text = std::move(text),
                  text_hash = std::move(text_hash), image_hash, chain,
                  nested_rdp, auth, size] {
    const clipboard_route route =
        clipboard_active_route(registry, clipboard_allow_broadcast(auth));
    log_clipboard_route(route, "local", "kind", "image");
    std::size_t sent = 0;
    std::size_t no_pull = 0;
    for (uint32_t id : route.targets) {
      const std::shared_ptr<session_info> peer = registry->find(id);
      if (!peer || !peer->authenticated) continue;
      std::shared_ptr<session_transport> transport = peer->transport.lock();
      if (!transport) continue;
      // The bytes travel through the id-based pull channel; a client that
      // cannot pull must not receive a files-only message it would mistake
      // for a file list.
      if (!peer->clipboard_pull) {
        // Authenticated and on the clipboard channel, but this client has no
        // pull path, so a picture would arrive as a files-only message it
        // would mistake for a file list. Counted, not silently skipped.
        ++no_pull;
        continue;
      }

      clipboard_offer_entry offer;
      offer.id = 1;
      offer.name = kClipboardImageName;
      offer.size = size;
      offer.image = png;
      std::vector<clipboard_offer_entry> offers;
      offers.push_back(offer);
      registry->set_clipboard_offer(id, std::move(offers), nested_rdp);

      uvcpp_json item;
      item["id"] = static_cast<uint64_t>(1);
      item["name"] = kClipboardImageName;
      item["size"] = size;
      uvcpp_json files = uvcpp_json::array();
      files.push_back(std::move(item));

      uvcpp_json image;
      image["id"] = static_cast<uint64_t>(1);
      image["name"] = kClipboardImageName;
      image["size"] = size;
      image["hash"] = image_hash;

      uvcpp_json out;
      out["type"] = "clipboard-sync";
      out["files"] = files;
      out["image"] = image;
      if (!text.empty()) {
        out["text"] = text;
        out["hash"] = text_hash;
        out["chain"] = chain;
      }
      if (nested_rdp) out["nested_rdp"] = true;
      send_json(transport.get(), out);
      ++sent;
    }
    diag().log(diag_level::info, "clipboard.image", std::string(),
               {{"direction", "out"},
                {"bytes", std::to_string(size)},
                {"viewers", std::to_string(sent)},
                {"no_pull", std::to_string(no_pull)},
                {"text", text.empty() ? "0" : "1"},
                {"active", std::to_string(route.active)},
                {"reason", clipboard_route_reason_name(route.reason)}});
    // The same copy as a total. A picture needs a pull-capable viewer, so
    // `images_unrouted` is not the same question as `announced_unrouted` for
    // text: a connected, authenticated viewer without the pull path counts here
    // even though the clipboard channel looked healthy.
    clipboard_sync_counters& counts = clipboard_counters();
    counts.images_announced.fetch_add(1, std::memory_order_relaxed);
    if (!text.empty()) {
      counts.images_with_text.fetch_add(1, std::memory_order_relaxed);
    }
    if (sent == 0) {
      counts.images_unrouted.fetch_add(1, std::memory_order_relaxed);
    }
  };
  if (post) {
    post(std::move(deliver));
  } else {
    deliver();
  }
}

/// Decodes the JSON wire form into the platform-neutral `input_event` the
/// injector test covers. Validation errors are filled in here so `inject_one`
/// never reports an empty `bad_input`.
bool decode_input_event(const uvcpp_json& j, input_event& out,
                        std::string& err) {
  if (!j.is_object()) {
    err = "input event must be an object";
    return false;
  }
  out = input_event{};
  const std::string kind = string_field(j, "k");
  out.kind_name = kind;
  if (kind == "sas") {
    out.type = input_event::kind::sas;
    return true;
  }
  if (kind == "move") {
    out.type = input_event::kind::move;
    if (!number_field(j, "x", out.x) || !number_field(j, "y", out.y)) {
      err = "move needs normalized x and y";
      return false;
    }
    out.has_xy = true;
    return true;
  }
  if (kind == "rel") {
    out.type = input_event::kind::rel;
    // A step, not a position: relative motion has no place on the screen, so
    // it must not be validated against 0..1 the way `move` is. The injector
    // clamps the step itself.
    if (!number_field(j, "dx", out.dx) || !number_field(j, "dy", out.dy)) {
      err = "rel needs dx and dy";
      return false;
    }
    out.has_delta = true;
    return true;
  }
  if (kind == "button") {
    out.type = input_event::kind::button;
    double button = 1;
    if (!number_field(j, "button", button)) {
      err = "button needs a button number";
      return false;
    }
    out.button = static_cast<int>(button);
    out.has_button = true;
    out.down = bool_field(j, "down", true);
    return true;
  }
  if (kind == "wheel") {
    out.type = input_event::kind::wheel;
    number_field(j, "dx", out.dx);
    number_field(j, "dy", out.dy);
    return true;
  }
  if (kind == "key") {
    out.type = input_event::kind::key;
    out.code = string_field(j, "code");
    if (out.code.empty()) {
      err = "key needs a code";
      return false;
    }
    out.down = bool_field(j, "down", true);
    // The lock keys are optional: a viewer that cannot read its own keyboard
    // state (or an older build) leaves both at -1 and the injector keeps its
    // previous behaviour.
    const auto caps = j.find("caps");
    if (caps != j.end() && caps->is_boolean()) {
      out.caps = caps->get<bool>() ? 1 : 0;
    }
    const auto num = j.find("num");
    if (num != j.end() && num->is_boolean()) {
      out.num = num->get<bool>() ? 1 : 0;
    }
    return true;
  }
  if (kind == "text") {
    out.type = input_event::kind::text;
    out.text = string_field(j, "text");
    if (out.text.empty() || out.text.size() > 4096) {
      err = "text must be 1..4096 bytes";
      return false;
    }
    return true;
  }
  err = "unknown input event kind: " + kind;
  return false;
}

bool send_frame_payload(const std::shared_ptr<session_info>& session,
                        uint16_t flags, uint64_t ts_us,
                        const std::vector<uint8_t>& payload,
                        const session_options* opt = nullptr) {
  const uint64_t now = now_ms();
  const uint8_t codec = payload.size() > 6 ? payload[6] : 0;
  const bool stream_frame = protocol::codec_is_stream(codec);
  uint8_t unused_deflate = 0;
  const bool pixel_tiles =
      protocol::deflate_variant_of(codec, unused_deflate) ||
      protocol::codec_is_deflated(codec);
  if (session->tile_state) {
    // An empty frame says "nothing changed" and carries no mode information:
    // leave the previous verdict alone so a stream session is not mistaken
    // for a tile one by an idle answer.
    if (stream_frame) {
      session->tile_state->last_tiles.store(false);
    } else if (payload.size() > protocol::kFrameHeaderSize) {
      session->tile_state->last_tiles.store(true);
    }
  }

  // Send-thread tile compression (issue #177). The capture payload is shared
  // by every viewer, so a per-viewer compressed copy is built here, on the
  // app-loop send thread -- never on the capture thread. Only viewers that
  // advertised `tile-deflate` get it; everyone else receives the exact bytes
  // an older host produced. Already-deflated capture payloads are skipped.
  const std::vector<uint8_t>* wire = &payload;
  std::vector<uint8_t> compressed;
  uint64_t encode_us = 0;
  const bool may_compress =
      pixel_tiles && session->tile_deflate && opt != nullptr &&
      opt->tile_compress_allowed && opt->capture != nullptr &&
      opt->capture->tile_compress_allowed();
  if (may_compress) {
    if (!session->tile_encoder) {
      // Z_BEST_SPEED: the send path runs at the frame cadence and a 1080p
      // keyframe must not hold the loop. The stream is reused across frames
      // so zlib does not allocate its window per frame.
      session->tile_encoder = std::make_shared<deflate_encoder>(1);
    }
    const auto start = std::chrono::steady_clock::now();
    tile_deflate_stats stats;
    std::string deflate_error;
    if (deflate_tile_frame(payload, /*negotiated=*/true, /*enabled=*/true,
                           *session->tile_encoder, compressed, stats,
                           deflate_error)) {
      wire = &compressed;
    }
    encode_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
  }

  // The transport-facing half locks the session's weak reference and skips the
  // frame when it is gone. Nothing below may touch a connection before that
  // lock succeeded.
  const auto send_start = std::chrono::steady_clock::now();
  const video_packet_result packet =
      send_frame_packet(session, flags, ts_us, *wire);
  const uint64_t send_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - send_start)
          .count());
  if (packet.status == video_packet_status::sent && pixel_tiles && opt != nullptr &&
      opt->capture != nullptr) {
    opt->capture->note_tile_send(wire->size() + protocol::kPacketHeaderSize,
                                 send_us);
  }
  switch (packet.status) {
    case video_packet_status::sent: {
      if (session->tile_state) {
        if (pixel_tiles) {
          // Count the whole MOLK packet on both sides so `tile_in_bytes` and
          // `tile_out_bytes` are directly comparable with the viewer's `rx`.
          session->tile_state->in_bytes.fetch_add(
              payload.size() + protocol::kPacketHeaderSize);
          session->tile_state->out_bytes.fetch_add(
              wire->size() + protocol::kPacketHeaderSize);
          session->tile_state->frames.fetch_add(1);
          session->tile_state->encode_us.store(encode_us);
        } else {
          session->tile_state->encode_us.store(0);
        }
      }
      return true;
    }
    case video_packet_status::no_transport: {
      // A push tick can win the race against teardown; that is expected, but a
      // broken session must not flood the log once per frame.
      constexpr uint64_t kLogIntervalMs = 2000;
      if (session->last_no_transport_log_ms == 0 ||
          now >= session->last_no_transport_log_ms + kLogIntervalMs) {
        session->last_no_transport_log_ms = now;
        diag().log(diag_level::debug, "video.drop", std::string(),
                   {{"reason", "no_transport"},
                    {"session_id", std::to_string(session->id)}});
      }
      return false;
    }
    case video_packet_status::encode_failed: {
      const std::shared_ptr<session_transport> transport =
          session->transport.lock();
      if (transport) send_error(transport.get(), "frame_build_failed", packet.error);
      return false;
    }
    case video_packet_status::refused_open:
    case video_packet_status::refused_closed: {
      const std::shared_ptr<session_transport> transport =
          session->transport.lock();
      if (!transport) return false;
      const bool open =
          packet.status == video_packet_status::refused_open;
      const video_send_status status = handle_video_send_result(
          false, open, now, session->video_drop,
          // A dropped frame leaves the viewer without a reference it needs.
          // Ask the capture for a new baseline, but not on every frame of a
          // burst.
          [&session, opt, now] {
            if (!opt || !opt->capture) return;
            // Keep the capture-side throttle in sync so the caller's own
            // recovery path does not ask for the same keyframe again in this
            // tick.
            session->last_keyframe_request_ms = now;
            opt->capture->request_keyframe();
          },
          [&transport, opt] {
            if (opt) send_stream_gap(transport.get());
          },
          [&transport] {
            send_error(transport.get(), "send_failed",
                       "could not queue frame");
          });
      (void)status;
      return false;
    }
  }
  return false;
}

/// Sends one captured frame.
///
/// In full-frame AV1 mode the captured picture is the AV1 payload alone; the
/// base tile payload is empty and is not sent, so the wire never carries the
/// same image twice. In the older split mode the tile frame goes first and the
/// AV1 patch follows as a tile refresh over the image just painted.
///
/// Returns false when the frame could not be given to this session at all
/// (an AV1-only picture for a viewer that cannot decode AV1).
/// The codec of a complete FRAME payload (the frame header's codec byte).
uint8_t frame_payload_codec(const std::vector<uint8_t>& payload) {
  const std::size_t offset = 6;
  if (payload.size() <= offset) return 0;
  return payload[offset];
}

/// The stream decoders this session advertised, in the shape the routing
/// helpers use. The four booleans are the only thing they need, so the send
/// path never builds a viewer list.
viewer_stream_caps viewer_caps_of(const session_info& session) {
  viewer_stream_caps caps;
  caps.av1 = session.av1_stream;
  caps.h264 = session.h264_stream;
  caps.vp9 = session.vp9_stream;
  caps.vp8 = session.vp8_stream;
  return caps;
}

/// True when the session can decode the frame's primary stream or one of its
/// extra variants. The primary is checked first: a frame that carries a
/// variant for another viewer's codec must still reach the viewer that can
/// decode the primary, or that viewer falls back to tiles whenever a second
/// viewer with a different codec joins.
bool frame_decodable(const std::shared_ptr<session_info>& session,
                     const captured_frame& frame) {
  const viewer_stream_caps caps = viewer_caps_of(*session);
  // A legacy viewer (or a page whose decoder probe has not reported yet)
  // advertises none of the stream flags. In "仅使用视频流" the host still
  // sends its stream picture; refusing every frame here left the viewer
  // with no picture at all. Treat "no declaration" as "take the primary".
  if (!caps.av1 && !caps.h264 && !caps.vp9 && !caps.vp8) return true;
  if (decodes_payload(caps, frame_payload_codec(frame.av1_payload))) return true;
  for (const auto& variant : frame.variants) {
    if (decodes_payload(caps, frame_payload_codec(variant.payload))) return true;
  }
  return false;
}

/// The stream payload this session should decode: the primary when it can,
/// otherwise the first decodable variant. Null for a tile frame or when the
/// session can decode neither.
const std::vector<uint8_t>* stream_payload_for(
    const std::shared_ptr<session_info>& session, const captured_frame& frame) {
  if (!frame.av1_only) return nullptr;
  const viewer_stream_caps caps = viewer_caps_of(*session);
  if (!caps.av1 && !caps.h264 && !caps.vp9 && !caps.vp8) {
    return &frame.av1_payload;
  }
  // Index 0 is `av1_payload` (the primary), 1..N are `variants`; the shared
  // helper checks the primary first for the reason documented above.
  const int index = choose_payload_index(
      caps, 1 + static_cast<int>(frame.variants.size()), [&frame](int i) {
        return i == 0 ? frame_payload_codec(frame.av1_payload)
                      : frame_payload_codec(
                            frame.variants[static_cast<std::size_t>(i - 1)]
                                .payload);
      });
  if (index == 0) return &frame.av1_payload;
  if (index > 0) {
    return &frame.variants[static_cast<std::size_t>(index - 1)].payload;
  }
  return nullptr;
}

/// Whether this frame starts a decodable chain *for this session*. The capture
/// marks `frame.keyframe` from the tile path (every tile present); a stream
/// frame's real key bit lives in its payload header and can be set while the
/// tile bookkeeping says delta (and the reverse). Replay start and the
/// session's "has a picture" state must follow what the viewer decodes.
bool frame_is_keyframe_for(const std::shared_ptr<session_info>& session,
                           const captured_frame& frame) {
  if (!frame.av1_only) return frame.keyframe;
  const std::vector<uint8_t>* payload = stream_payload_for(session, frame);
  return payload != nullptr &&
         protocol::frame_payload_is_keyframe(payload->data(), payload->size());
}

/// Audio and voice take the realtime channel when the session has one: the
/// WebRTC audio channel is unreliable and unordered, so a packet never queues
/// behind video, file bytes or retransmissions.
bool send_realtime_audio(const std::weak_ptr<session_info>& weak_session,
                         const std::vector<uint8_t>& packet) {
#if MOLINK_HAVE_WEBRTC
  const std::shared_ptr<session_info> session = weak_session.lock();
  if (session && session->rtc && session->rtc->audio_open()) {
    return session->rtc->send_audio(packet.data(), packet.size());
  }
#else
  (void)weak_session;
  (void)packet;
#endif
  return false;
}

/// File chunks take the dedicated reliable channel when the session has one:
/// its own SCTP stream, so a transfer never occupies the control queue.
bool send_realtime_file(const std::weak_ptr<session_info>& weak_session,
                        const std::vector<uint8_t>& packet) {
#if MOLINK_HAVE_WEBRTC
  const std::shared_ptr<session_info> session = weak_session.lock();
  if (session && session->rtc && session->rtc->file_open()) {
    return session->rtc->send_file(packet.data(), packet.size());
  }
#else
  (void)weak_session;
  (void)packet;
#endif
  return false;
}

enum class frame_send_outcome {
  sent,               ///< the frame (or its RTC picture) reached the viewer
  bootstrap_keyframe, ///< not sent: the viewer has no picture, ask for a key
  refused,            ///< the transport refused the packet
};

frame_send_outcome send_frame_with_av1(
    const std::shared_ptr<session_info>& session, const captured_frame& frame,
    const session_options* opt = nullptr) {
  // The pipeline diagnostic measures from capture completion (when the pixels
  // were in hand), not from publish time. Older sources leave it zero; fall
  // back to the wire timestamp so the line still has an age.
  const uint64_t capture_done_us =
      frame.capture_done_us != 0 ? frame.capture_done_us : frame.ts_us;
  const auto note_sent = [&frame, capture_done_us, &session](uint64_t bytes) {
    video_pipeline().note_sent(capture_done_us, bytes);
    if (!diag().would_log(diag_level::debug)) return;
    const uint64_t now = pipeline_now_us();
    diag().log(diag_level::debug, "video.send", std::string(),
               {{"viewer", std::to_string(session->id)},
                {"seq", std::to_string(frame.seq)},
                {"age_ms", std::to_string(now > capture_done_us
                                              ? (now - capture_done_us) / 1000
                                              : 0)},
                {"bytes", std::to_string(bytes)}});
  };
  // Per-viewer stream accounting. The capture can carry two streams for two
  // viewers with different decoders, so one global byte count cannot say which
  // rung a given viewer is on; these three fields can. Wire bytes include the
  // packet header, the same way the tile counters count them.
  const auto note_stream_sent = [&session](uint64_t bytes, uint8_t codec) {
    ++session->stream_frames;
    session->stream_bytes += bytes;
    session->stream_codec = codec;
    // The same bytes, folded into a two-second window, so the stats panel can
    // show the bitrate this viewer is receiving now instead of only the
    // lifetime total, which cannot distinguish a stepped-down ladder from a
    // stream that never changed.
    if (session->stream_rate) {
      note_byte_rate(*session->stream_rate, bytes, now_ms());
    }
  };
  if (frame.av1_only) {
    // The primary stream bytes are `av1_payload` (the field predates VP9/H.264
    // primaries); `variants` are the rungs below it. A viewer that can decode
    // the primary must get it: preferring the first decodable variant sent
    // H.264 to a viewer that had asked for, and decodes, VP9/AV1, so the
    // primary encoder did double work and the better codec was never used.
    const std::vector<uint8_t>* stream_bytes = stream_payload_for(session, frame);
    if (stream_bytes == nullptr) return frame_send_outcome::refused;
    // The packet's key bit and the decision to send a delta at all follow the
    // payload's own frame header. `frame.keyframe` describes the tile path and
    // was false on stream keyframes, so it both mislabelled the packet and let
    // a delta go to a viewer with no reference picture.
    const frame_send_plan plan =
        plan_frame_send(session->has_image, *stream_bytes);
    if (!plan.send) return frame_send_outcome::bootstrap_keyframe;
#if MOLINK_HAVE_WEBRTC
    // WebRTC path: the H.264 stream goes out as RTP on the video track, which
    // the browser decodes natively. The MOLK packet stays off the wire, so the
    // same picture is not paid for twice.
    if (session->rtc && session->rtc->video_open() &&
        frame_payload_codec(*stream_bytes) ==
            static_cast<uint8_t>(protocol::codec::h264_stream)) {
      protocol::parsed_frame parsed;
      std::string parse_error;
      if (protocol::parse_frame_payload(stream_bytes->data(),
                                        stream_bytes->size(), parsed,
                                        parse_error) &&
          !parsed.tiles.empty()) {
        const protocol::tile_view& view = parsed.tiles.front();
        if (session->rtc->send_video(view.data, view.size, frame.ts_us)) {
          ++session->frames_sent;
          note_sent(view.size);
          note_stream_sent(view.size, frame_payload_codec(*stream_bytes));
          return frame_send_outcome::sent;
        }
      }
    }
#endif
    const bool sent = send_frame_payload(session, plan.packet_flags,
                                         frame.ts_us, *stream_bytes, opt);
    if (sent) {
      note_sent(stream_bytes->size() + protocol::kPacketHeaderSize);
      note_stream_sent(stream_bytes->size() + protocol::kPacketHeaderSize,
                       frame_payload_codec(*stream_bytes));
    }
    return sent ? frame_send_outcome::sent : frame_send_outcome::refused;
  }
  const frame_send_plan plan = plan_frame_send(session->has_image, frame.payload);
  if (!plan.send) return frame_send_outcome::bootstrap_keyframe;
  if (!send_frame_payload(session, plan.packet_flags, frame.ts_us,
                          frame.payload, opt)) {
    return frame_send_outcome::refused;
  }
  note_sent(frame.payload.size() + protocol::kPacketHeaderSize);
  if (session->av1 && !frame.av1_payload.empty()) {
    if (send_frame_payload(session, protocol::kPacketFlagTileRefresh,
                           frame.ts_us, frame.av1_payload, opt)) {
      video_pipeline().note_sent_bytes(frame.av1_payload.size() +
                                       protocol::kPacketHeaderSize);
    }
  }
  return frame_send_outcome::sent;
}

/// A frame with no tiles. It still advances the wire sequence, which tells the
/// client "nothing changed" without leaving its request in flight forever.
void send_empty_frame(session_transport* transport,
                      const std::shared_ptr<session_info>& session,
                      uint16_t width, uint16_t height, bool keyframe) {
  protocol::frame_header header;
  // The capture sequence this session is up to, not the wire sequence: an
  // empty frame says "state unchanged at capture N".
  header.frame_seq =
      session->last_capture_seq >= 0
          ? static_cast<uint32_t>(session->last_capture_seq)
          : 0;
  header.codec = static_cast<uint8_t>(protocol::codec::bgra);
  header.flags = keyframe ? protocol::kFrameFlagKeyframe
                          : protocol::kFrameFlagPartial;
  header.screen_w = width;
  header.screen_h = height;
  header.tile_w = 0;
  header.tile_h = 0;

  std::vector<uint8_t> payload;
  std::string err;
  if (!protocol::build_frame_payload(header, {}, payload, err)) {
    send_error(transport, "frame_build_failed", err);
    return;
  }
  send_frame_payload(session, keyframe ? protocol::kPacketFlagKeyframe : 0,
                     epoch_us(), payload);
}


struct refresh_rect {
  int x = 0;
  int y = 0;
  int w = 0;
  int h = 0;
};

/// Merges request rectangles into maximal 128 px cell rectangles (row runs
/// stacked vertically when their column span matches). A viewer already sends
/// merged rects, so this is mainly a safety net for older clients and the
/// missed-frame replay path: a whole-screen loss becomes one rectangle.
std::vector<refresh_rect> merge_refresh_rects(
    const std::vector<refresh_rect>& rects, int width, int height) {
  if (rects.empty() || width <= 0 || height <= 0) return {};
  const int cols = (width + 127) / 128;
  const int rows = (height + 127) / 128;
  std::vector<uint8_t> mask(static_cast<std::size_t>(cols) * rows, 0);
  for (const refresh_rect& rect : rects) {
    int x = (rect.x / 128) * 128;
    int y = (rect.y / 128) * 128;
    int w = rect.w;
    int h = rect.h;
    if (w <= 0 || h <= 0) continue;
    const int c0 = std::clamp(x / 128, 0, cols - 1);
    const int c1 =
        std::clamp((x + w - 1) / 128, 0, cols - 1);
    const int r0 = std::clamp(y / 128, 0, rows - 1);
    const int r1 =
        std::clamp((y + h - 1) / 128, 0, rows - 1);
    for (int row = r0; row <= r1; ++row) {
      for (int col = c0; col <= c1; ++col) {
        mask[static_cast<std::size_t>(row) * cols + col] = 1;
      }
    }
  }
  struct run {
    int c0 = 0;
    int c1 = 0;
    int r0 = 0;
    int r1 = 0;
  };
  std::vector<run> active;
  std::vector<refresh_rect> merged;
  auto emit = [&](const run& item) {
    const int x = item.c0 * 128;
    const int y = item.r0 * 128;
    const int w = std::min(width - x, (item.c1 - item.c0 + 1) * 128);
    const int h = std::min(height - y, (item.r1 - item.r0 + 1) * 128);
    if (w > 0 && h > 0) merged.push_back({x, y, w, h});
  };
  for (int row = 0; row <= rows; ++row) {
    std::vector<std::pair<int, int>> row_runs;
    if (row < rows) {
      for (int col = 0; col < cols;) {
        if (mask[static_cast<std::size_t>(row) * cols + col] == 0) {
          ++col;
          continue;
        }
        int end = col + 1;
        while (end < cols &&
               mask[static_cast<std::size_t>(row) * cols + end] != 0) {
          ++end;
        }
        row_runs.emplace_back(col, end - 1);
        col = end;
      }
    }
    std::vector<run> next;
    for (const run& previous : active) {
      bool extended = false;
      for (const auto& [c0, c1] : row_runs) {
        if (c0 == previous.c0 && c1 == previous.c1) {
          run grown = previous;
          grown.r1 = row;
          next.push_back(grown);
          extended = true;
          break;
        }
      }
      if (!extended) emit(previous);
    }
    for (const auto& [c0, c1] : row_runs) {
      bool carried = false;
      for (const run& grown : next) {
        if (grown.c0 == c0 && grown.c1 == c1) {
          carried = true;
          break;
        }
      }
      if (carried) continue;
      bool was_active = false;
      for (const run& previous : active) {
        if (previous.c0 == c0 && previous.c1 == c1) {
          was_active = true;
          break;
        }
      }
      if (was_active) continue;
      next.push_back({c0, c1, row, row});
    }
    active = std::move(next);
  }
  std::sort(merged.begin(), merged.end(),
            [](const refresh_rect& left, const refresh_rect& right) {
              return left.y != right.y ? left.y < right.y : left.x < right.x;
            });
  return merged;
}

/// Answer a tile-level refresh from the current pixels. This replaces the
/// named rectangles without sending a full keyframe, which is what a bad link
/// needs: it is the same size as the damaged area and does not reset the whole
/// picture.
bool send_tile_refresh(session_transport* transport,
                       const std::shared_ptr<session_info>& session,
                       const session_options& opt,
                       const std::vector<refresh_rect>& rects,
                       std::string& err) {
  if (!opt.capture || rects.empty()) {
    err = "no refresh requested";
    return false;
  }
  std::vector<uint8_t> pixels;
  int width = 0;
  int height = 0;
  if (!opt.capture->copy_pixels(pixels, width, height) || width <= 0 ||
      height <= 0 ||
      pixels.size() != static_cast<std::size_t>(width) * height * 4) {
    err = "no pixel snapshot";
    return false;
  }
  const std::vector<refresh_rect> merged =
      merge_refresh_rects(rects, width, height);
  uint64_t covered = 0;
  for (const refresh_rect& rect : merged) {
    covered += static_cast<uint64_t>(rect.w) * rect.h;
  }
  const uint64_t screen =
      static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
  // A request covering most of the screen is cheaper as one complete picture:
  // build one full-screen blob and flag the frame as a keyframe instead of
  // shipping many fragments.
  const bool full_refresh = screen > 0 && covered * 100 >= screen * 65;
  std::vector<protocol::tile_blob> tiles;
  auto push_tile = [&](int rx, int ry, int rw, int rh) {
    const int x = std::clamp(rx, 0, width - 1);
    const int y = std::clamp(ry, 0, height - 1);
    const int w = std::min(rw, width - x);
    const int h = std::min(rh, height - y);
    if (w <= 0 || h <= 0) return;
    protocol::tile_blob tile;
    tile.x = static_cast<uint16_t>(x);
    tile.y = static_cast<uint16_t>(y);
    tile.w = static_cast<uint16_t>(w);
    tile.h = static_cast<uint16_t>(h);
    tile.data.resize(static_cast<std::size_t>(w) * h * 4);
    for (int row = 0; row < h; ++row) {
      std::memcpy(tile.data.data() + static_cast<std::size_t>(row) * w * 4,
                  pixels.data() +
                      (static_cast<std::size_t>(y + row) * width + x) * 4,
                  static_cast<std::size_t>(w) * 4);
    }
    tiles.push_back(std::move(tile));
  };
  if (full_refresh) {
    push_tile(0, 0, width, height);
  } else {
    for (const refresh_rect& rect : merged) {
      push_tile(rect.x, rect.y, rect.w, rect.h);
    }
  }
  if (tiles.empty()) {
    err = "refresh rectangles were empty";
    return false;
  }
  // A refresh that covers the whole screen leaves the viewer with a complete
  // picture, exactly like a keyframe. Mark it as one in the frame header: the
  // page refuses a tile refresh until it has an image, so without the flag the
  // bootstrap refresh was thrown away and the session stayed on "waiting for
  // the first frame" even though the host had just sent it the whole desktop.
  protocol::frame_header header;
  header.frame_seq = 0;
  header.codec = static_cast<uint8_t>(protocol::codec::bgra);
  header.flags = protocol::kFrameFlagPartial;
  if (full_refresh) header.flags |= protocol::kFrameFlagKeyframe;
  header.screen_w = static_cast<uint16_t>(width);
  header.screen_h = static_cast<uint16_t>(height);
  header.tile_w = 128;
  header.tile_h = 128;
  encode_options encoding;
  encoding.compress = true;
  // A refresh is a patch of the live picture: it has to be produced in the
  // preset's own format, or a monochrome session gets colour patches painted
  // over it (the old hard-coded BGRA did exactly that in turbo).
  encoding.format = opt.capture->frame_format();
  encoding.effort = compression_effort::fast;
  std::vector<uint8_t> payload;
  // Tile refreshes are already a patch; never split them into AV1 here.
  if (!encode_capture_frame(header, tiles, encoding, nullptr, 0, payload,
                            nullptr, err)) {
    return false;
  }
  if (!send_frame_payload(session, protocol::kPacketFlagTileRefresh,
                          epoch_us(), payload, &opt)) {
    return false;
  }
  // The full-screen refresh above was flagged as a keyframe, so it counts as
  // the session's first complete picture; tile clocks can start flowing.
  if (full_refresh) session->has_image = true;
  return true;
}

/// Cursor bitmap and position are sent alongside frames: they are small, change
/// independently of screen damage, and are not part of an X11 grab.
void maybe_send_cursor(session_transport* transport,
                       const std::shared_ptr<session_info>& session,
                       const session_options& opt) {
  if (!opt.capture) return;
  cursor_snapshot cursor;
  if (!opt.capture->cursor(cursor)) return;

  const bool visible = cursor.width > 0 && cursor.height > 0;
  if (!visible) {
    if (session->cursor_visible) {
      uvcpp_json j;
      j["type"] = "cursor-position";
      j["visible"] = false;
      send_json(transport, j);
      session->cursor_visible = false;
    }
    return;
  }

  if (!session->cursor_has_shape || cursor.serial != session->cursor_serial) {
    uvcpp_json j;
    j["type"] = "cursor";
    j["serial"] = cursor.serial;
    j["w"] = cursor.width;
    j["h"] = cursor.height;
    j["hotspotX"] = cursor.hotspot_x;
    j["hotspotY"] = cursor.hotspot_y;
    j["rgba"] = base64_encode(cursor.rgba.data(), cursor.rgba.size());
    send_json(transport, j);
    session->cursor_serial = cursor.serial;
    session->cursor_has_shape = true;
    session->cursor_x = INT32_MIN;  // force a position after a shape change
  }

  if (cursor.x != session->cursor_x || cursor.y != session->cursor_y ||
      !session->cursor_visible) {
    uvcpp_json j;
    j["type"] = "cursor-position";
    j["x"] = cursor.x;
    j["y"] = cursor.y;
    j["visible"] = true;
    send_json(transport, j);
    session->cursor_x = cursor.x;
    session->cursor_y = cursor.y;
    session->cursor_visible = true;
  }
}

/// Sends whatever this session still needs to reach the newest capture.
///
/// @param push the host drives the clock for this session: when there is
///        nothing new, send nothing at all. A polling client has a request in
///        flight and still needs the empty frame to hear back; a pushed one
///        must not pay a packet for every idle tick.
void send_capture_frame(session_transport* transport,
                        const std::shared_ptr<session_info>& session,
                        const session_options& opt, bool push = false) {
  if (!opt.capture) {
    send_empty_frame(transport, session, 0, 0, false);
    return;
  }
  // Per-session keyframe throttle. The push clock calls this function at the
  // capture rate; a session without a picture would otherwise request a
  // keyframe every tick, and each request makes the capture publish a
  // full-screen frame -- expensive, and it marks every tile-clock cell as
  // changed, which sends every *other* viewer after the whole screen too.
  const auto ask_keyframe = [&opt, &session](uint64_t min_interval_ms = 1000) {
    if (!opt.capture) return;
    const uint64_t now = now_ms();
    if (session->last_keyframe_request_ms != 0 &&
        now - session->last_keyframe_request_ms < min_interval_ms) {
      return;
    }
    session->last_keyframe_request_ms = now;
    session->keyframe_requested_us = pipeline_now_us();
    opt.capture->request_keyframe();
  };

  const std::shared_ptr<const captured_frame> latest = opt.capture->latest();
  if (!latest) {
    // Capture has not produced anything yet; let the client keep polling. A
    // pushed session has nothing in flight, so an empty frame every tick would
    // be pure noise until the first capture lands.
    if (!push) send_empty_frame(transport, session, 0, 0, false);
    return;
  }

  // Per-session toolbar "平铺" while the host itself stays in stream mode:
  // send this viewer full-screen tile refreshes and never the shared stream
  // picture. Host settings and every other session keep streaming.
  if (session->stream_tiles) {
    const uint64_t now = now_ms();
    if (push && session->has_image && session->last_capture_seq >= 0 &&
        static_cast<uint32_t>(session->last_capture_seq) >= latest->seq) {
      return;
    }
    if (session->has_image && session->last_tile_send_ms != 0 &&
        now >= session->last_tile_send_ms &&
        now - session->last_tile_send_ms < 100) {
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
    const std::vector<refresh_rect> full{{0, 0, latest->width,
                                          latest->height}};
    std::string refresh_error;
    if (send_tile_refresh(transport, session, opt, full, refresh_error)) {
      session->last_capture_seq = static_cast<int64_t>(latest->seq);
      session->last_tile_send_ms = now;
      return;
    }
    if (!push) {
      send_empty_frame(transport, session, latest->width, latest->height,
                       false);
    }
    return;
  }
  // Stream-only capture with no stream picture yet (or no buildable encoder
  // after a rollback): never hand the viewer a tile picture. A pull gets an
  // empty keepalive; a pushed session waits for the first stream frame.
  if (opt.capture->stream_only_mode() && !latest->av1_only) {
    if (!push) {
      send_empty_frame(transport, session, latest->width, latest->height,
                       false);
    }
    return;
  }

  int64_t start_seq = -1;
  if (!session->has_image) {
    const uint64_t request_now_us = pipeline_now_us();
    // History keyframes past the 1 s replay window are obsolete, and a
    // keyframe older than the session's own request cannot answer it (a
    // skipped stream needs a fresh intra picture, not an old one).
    const auto keyframe_still_useful = [&](const captured_frame& frame) {
      if (frame.ts_us != 0 && request_now_us > frame.ts_us &&
          request_now_us - frame.ts_us > kReplayMaxAgeUs) {
        return false;
      }
      if (session->keyframe_requested_us != 0 &&
          frame.ts_us < session->keyframe_requested_us) {
        return false;
      }
      return true;
    };
    // The newest frame is usually a delta. Look back through the short
    // capture history for the keyframe instead of waiting for a fresh one;
    // otherwise a client that misses the exact keyframe moment keeps getting
    // empty frames.
    start_seq = frame_is_keyframe_for(session, *latest) &&
                        keyframe_still_useful(*latest)
                    ? static_cast<int64_t>(latest->seq)
                    : -1;
    if (start_seq < 0) {
      for (uint32_t back = 0;
           back < kReplayMaxFrames && latest->seq >= back; ++back) {
        const auto candidate = opt.capture->find(latest->seq - back);
        if (candidate && frame_is_keyframe_for(session, *candidate) &&
            keyframe_still_useful(*candidate)) {
          start_seq = candidate->seq;
          break;
        }
      }
    }
    if (start_seq < 0) {
      // No keyframe is left in the replay history. On a tile-capture host the
      // history can have evicted the only keyframe while the desktop stayed
      // still (DXGI produces no frames, and a GDI host may have been idle for
      // longer than the one-second history). Asking the capture is the plan A,
      // but a capture that is stuck or switching desktops can leave the viewer
      // on "waiting for a picture" indefinitely. A full-screen refresh reads
      // the *current* pixels directly and is not gated on the capture's
      // keyframe state, so it always bootstraps the picture. Only for a tile
      // capture: a stream viewer would have its tiles overwritten by the next
      // stream keyframe anyway, and the refresh is the heaviest picture this
      // host can produce -- one uncompressed full screen, 4 MB at 1280x800,
      // for a viewer that would otherwise need a few kilobytes of stream
      // keyframe (issue #500). The newest frame's codec is not the test: the
      // encoder holds a picture for a tick every so often, which made
      // `av1_only` false while the stream was live and let a slow viewer pay
      // the full-screen refresh instead of waiting one frame.
      if (!opt.capture->stream_on()) {
        const uint64_t now = now_ms();
        if (session->last_keyframe_request_ms == 0 ||
            now - session->last_keyframe_request_ms >= 1000) {
          session->last_keyframe_request_ms = now;
          session->keyframe_requested_us = pipeline_now_us();
          const std::vector<refresh_rect> full{{0, 0, latest->width,
                                                latest->height}};
          std::string refresh_error;
          if (send_tile_refresh(transport, session, opt, full,
                                refresh_error)) {
            video_pipeline().note_dropped(latest->seq);
            session->last_capture_seq = static_cast<int64_t>(latest->seq);
            return;
          }
        }
      }
      ask_keyframe();
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
    // A session that joins while the capture is on the stream must not start
    // from a tile keyframe: that full-screen tile frame is the expensive one
    // and it made the first second of a session stutter before the stream
    // took over. Wait for the stream's own keyframe instead, which follows
    // within a frame.
    // Only while the newest frame really is a stream frame: a capture whose
    // encoder fell back to tiles (or whose viewer set cannot decode the
    // stream) must let the session start from the tile keyframe, otherwise
    // it waits for a keyframe that will never be produced. A stream-pinned
    // host that has not had a viewer yet only has its pre-viewer warm-up tile
    // frame cached; stream_fallback_pending() reports that the first stream
    // keyframe is coming, so wait for it instead of replaying that tile.
    if ((opt.capture->stream_on() && latest->av1_only) ||
        (opt.capture->stream_fallback_pending() && !latest->av1_only)) {
      const std::shared_ptr<const captured_frame> start =
          opt.capture->find(static_cast<uint32_t>(start_seq));
      if (!start || !start->av1_only) {
        ask_keyframe();
        if (!push) {
          send_empty_frame(transport, session, latest->width, latest->height,
                           false);
        }
        return;
      }
    }
    session->last_capture_seq = start_seq - 1;
  }

  const int64_t last = session->last_capture_seq;
  {
    // Backlog this session still has to carry: the newest capture minus what
    // it has already been handed. The summary reports the worst session in
    // the window, which is the one a viewer would see as a stall.
    const uint64_t sent_seq =
        last >= 0 ? static_cast<uint64_t>(last) : latest->seq;
    video_pipeline().note_send_state(sent_seq, latest->seq);
  }
  if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
    static thread_local uint64_t last_idle_log = 0;
    const uint64_t idle_now = now_ms();
    if (idle_now - last_idle_log >= 1000) {
      last_idle_log = idle_now;
      std::fprintf(stderr,
                   "host: send state viewer=%u last=%lld latest=%u has_image=%d "
                   "target_fps=%d viewer_paint=%.0f dropped=%d ack=%lld "
                   "frame_ack=%d\n",
                   session->id, static_cast<long long>(last), latest->seq,
                   session->has_image ? 1 : 0, opt.capture->target_fps(),
                   session->viewer_paint_fps, session->viewer_dropped,
                   static_cast<long long>(session->viewer_ack_seq),
                   session->frame_ack ? 1 : 0);
    }
  }
  if (last >= 0 && static_cast<uint32_t>(last) >= latest->seq) {
    // Nothing new since the last response. Answer anyway so the client's
    // request does not stay in flight -- unless the host owns the clock, in
    // which case an idle tick costs nothing.
    if (!push) {
      send_empty_frame(transport, session, latest->width, latest->height,
                       false);
    }
    return;
  }
  // A session without a picture replays from the keyframe it found above,
  // which may be frame 0. Treating last == -1 as "nothing to send" here
  // would leave a fresh session staring at empty frames forever.
  if (last < 0 && start_seq < 0) {
    send_empty_frame(transport, session, latest->width, latest->height, false);
    return;
  }

  // Replay every frame the session has not seen. Capture keeps a bounded
  // history precisely so a poll that arrived late does not need a keyframe.
  uint32_t first = last < 0 ? static_cast<uint32_t>(start_seq)
                            : static_cast<uint32_t>(last) + 1;
  if (first > latest->seq) {
    send_empty_frame(transport, session, latest->width, latest->height, false);
    return;
  }
  // Tiles are changed pixels, not prediction. Skipping ahead is only for a
  // viewer that is actually behind (it reports drops, or the backlog is more
  // than a fraction of a second): doing it all the time made a link with
  // bandwidth to spare look choppy. A stream frame can never be skipped -- it
  // references the previous picture.
  const bool tiles = !opt.capture->stream_on();
  const bool viewer_behind = session->viewer_dropped >= 3;
  if (tiles && session->has_image && first + 1 <= latest->seq &&
      (viewer_behind || latest->seq - first > 8)) {
    video_pipeline().note_dropped(latest->seq - first);
    first = latest->seq;
  }
  // Issue #500: a pushed viewer that is still painting older pictures must not
  // be handed the backlog. The push clock already lowers its rate, but this
  // function replays every capture frame since the last send, so a viewer
  // painting 1 fps on a 30 fps capture was still sent the whole 30 fps -- the
  // bytes followed the capture rate, and the queue behind the viewer kept the
  // link saturated (72 259 kbps on a 1280x800 host). Tiles jump to the newest
  // delta; the tile clock repairs the cells in between. A stream delta
  // references the picture before it, so the chain cannot resume mid-way: ask
  // for a keyframe and restart from it at the rate the viewer can paint.
  // The comparison uses the constant window: it is about how many capture
  // frames a viewer can be behind, not how many pictures it may hold unpainted.
  if (viewer_backlog_beyond_window(video_push_clock::kAckWindowFrames, push,
                                   session->frame_ack,
                                   latest->seq - first + 1)) {
    // Drop the backlog, but never the newest picture. Tiles jump to the newest
    // delta (the tile clock repairs skipped cells). A stream delta references
    // the previous picture, so skipping its chain needs one fresh keyframe
    // from capture -- never an old history keyframe and never an empty frame.
    video_pipeline().note_dropped(latest->seq - first + 1);
    const skip_to_latest_plan plan = plan_skip_to_latest(
        latest->av1_only, frame_is_keyframe_for(session, *latest));
    if (plan.send_latest) {
      first = latest->seq;
    } else {
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe(1000);
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
  }
  const uint32_t last_to_send = latest->seq;
  const uint32_t missing = last_to_send - first + 1;

  const uint64_t now_us = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
  const auto oldest_pending = opt.capture->find(first);
  const uint64_t oldest_age_us =
      oldest_pending && now_us > oldest_pending->ts_us
          ? now_us - oldest_pending->ts_us
          : 0;
  const replay_action action =
      choose_replay_action(missing, oldest_age_us, session->has_image);
  const char* action_name =
      action == replay_action::replay
          ? "replay"
          : (action == replay_action::skip_to_latest ? "skip_latest"
                                                      : "keyframe");
  const uint32_t selected_seq =
      action == replay_action::replay ? first : latest->seq;
  const auto selected_frame = opt.capture->find(selected_seq);
  const uint64_t selected_ts =
      selected_frame ? selected_frame->ts_us : latest->ts_us;
  const long long selected_age_ms =
      now_us > selected_ts
          ? static_cast<long long>((now_us - selected_ts) / 1000)
          : 0;
  if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
    static thread_local uint64_t last_action_log = 0;
    const uint64_t action_now = now_ms();
    if (action_now - last_action_log >= 1000) {
      last_action_log = action_now;
      std::fprintf(stderr,
                   "host: replay action=%d name=%s missing=%u "
                   "oldest_age_us=%llu last=%lld latest=%u selected=%u "
                   "selected_age_ms=%lld\n",
                   static_cast<int>(action), action_name, missing,
                   static_cast<unsigned long long>(oldest_age_us),
                   static_cast<long long>(last), latest->seq, selected_seq,
                   selected_age_ms);
    }
  }
  if (action == replay_action::skip_to_latest) {
    // Discard the obsolete backlog and transmit the newest frame now. A stream
    // delta whose reference chain was skipped needs a fresh keyframe from
    // capture; ask (throttled) and wait for it rather than sending an empty
    // frame or replaying an old history keyframe.
    video_pipeline().note_dropped(missing);
    const skip_to_latest_plan plan = plan_skip_to_latest(
        latest->av1_only, frame_is_keyframe_for(session, *latest));
    if (!plan.send_latest) {
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe(1000);
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
    first = latest->seq;
  }
  if (action == replay_action::request_keyframe) {
    session->last_capture_seq = -1;
    ask_keyframe(1000);
    if (!push) {
      send_empty_frame(transport, session, latest->width, latest->height,
                       false);
    }
    return;
  }


  uint32_t seq = first;
  while (seq <= last_to_send) {
    const std::shared_ptr<const captured_frame> frame = opt.capture->find(seq);
    if (!frame) {
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr, "host: replay missing frame seq=%u\n", seq);
      }
      // The replay history has evicted this frame. A viewer with a valid base
      // can jump to the newest picture (tile clock repairs skipped cells); a
      // stream delta that lost its reference chain needs a fresh keyframe.
      if (session->has_image) {
        video_pipeline().note_dropped(latest->seq - seq + 1);
        if (latest->av1_only &&
            !frame_is_keyframe_for(session, *latest)) {
          session->has_image = false;
          session->last_capture_seq = -1;
          ask_keyframe(1000);
          if (!push) {
            send_empty_frame(transport, session, latest->width, latest->height,
                             false);
          }
          return;
        }
        // Jump to the newest frame instead of dropping the whole tick.
        seq = latest->seq;
        continue;
      }
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe(1000);
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
    if (now_us > frame->ts_us && now_us - frame->ts_us > 1000000ULL) {
      // The client missed this and everything after it. If it already has a
      // picture on the tile path, patch just the missed rectangles from the
      // current pixels; that is far cheaper than a keyframe on a bad link.
      // A stream delta cannot be patched from tiles: ask for a fresh keyframe.
      if (session->has_image && !latest->av1_only) {
        std::vector<refresh_rect> rects;
        for (uint32_t s = static_cast<uint32_t>(last) + 1;
             s <= latest->seq && rects.size() < 4096; ++s) {
          const auto missed = opt.capture->find(s);
          if (!missed) continue;
          // The base payload has the AV1 rectangles removed. Include the
          // patch's rectangles too, otherwise the cheap recovery skips
          // exactly the largest changed areas.
          auto collect = [&rects](const std::vector<uint8_t>& payload) {
            if (payload.empty()) return;
            protocol::parsed_frame parsed;
            std::string parse_error;
            if (!protocol::parse_frame_payload(payload.data(), payload.size(),
                                               parsed, parse_error)) {
              return;
            }
            for (const auto& tile : parsed.tiles) {
              if (rects.size() >= 4096) break;
              rects.push_back({tile.x, tile.y, tile.w, tile.h});
            }
          };
          collect(missed->payload);
          collect(missed->av1_payload);
        }
        std::string refresh_error;
        if (send_tile_refresh(transport, session, opt, rects,
                              refresh_error)) {
          video_pipeline().note_dropped(latest->seq - first + 1);
          session->last_capture_seq = latest->seq;
          return;
        }
      }
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe(1000);
      if (!push) {
        send_empty_frame(transport, session, latest->width, latest->height,
                         false);
      }
      return;
    }
    if (frame->av1_only && !frame_decodable(session, *frame)) {
      // A viewer that cannot decode AV1 joined while the capture was already
      // building AV1-only frames. Drop back to "no picture" so the next poll
      // replays a tile keyframe; the supervisor turns AV1 off for the next
      // capture because not every session supports it.
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe(1000);
      if (!push) {
        send_empty_frame(transport, session, frame->width, frame->height,
                         false);
      }
      return;
    }
    if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      static thread_local uint64_t last_send_log = 0;
      static thread_local int stream_count = 0;
      static thread_local int tile_count = 0;
      static thread_local std::size_t last_size = 0;
      if (frame->av1_only) {
        ++stream_count;
        last_size = frame->av1_payload.size();
      } else {
        ++tile_count;
        last_size = frame->payload.size();
      }
      const uint64_t now_ms2 = now_ms();
      if (now_ms2 - last_send_log >= 1000) {
        last_send_log = now_ms2;
        std::fprintf(stderr,
                     "host: sent viewer=%u stream=%d tiles=%d last_bytes=%zu\n",
                     session->id, stream_count, tile_count, last_size);
        stream_count = 0;
        tile_count = 0;
      }
    }
    // stream_epoch_id: sent before the first frame of a new mode so the
    // viewer drops its old tile image / video reference queue and waits for
    // the keyframe that starts the epoch.
    if (frame->stream_epoch != session->stream_epoch) {
      session->stream_epoch = frame->stream_epoch;
      uvcpp_json epoch_msg;
      epoch_msg["type"] = "stream-epoch";
      epoch_msg["epoch"] = frame->stream_epoch;
      epoch_msg["mode"] = frame->av1_only ? "video" : "tiles";
      send_json(transport, epoch_msg);
    }
    // An encoder can hand back an AV1 frame whose payload is empty: the capture
    // found nothing to encode, or the encoder declined while it rebuilt after a
    // switch. Sending that as a frame makes the transport refuse it, which logs
    // `stream refused ... codec=9 key=1 size=0` in a tight loop and, on the
    // viewer side, looks like a session that connects and never paints.
    // Treat it as "nothing to send"; only a viewer without a picture still
    // needs a keyframe.
    if (frame->av1_only && frame->av1_payload.empty()) {
      if (!session->has_image) ask_keyframe(1000);
      return;
    }
    const frame_send_outcome outcome =
        send_frame_with_av1(session, *frame, &opt);
    if (outcome == frame_send_outcome::bootstrap_keyframe) {
      // The viewer has no picture and this frame is a delta it could only
      // drop. Do not spend the link on it: ask for a keyframe and let the
      // pending pull complete. This is the sender-side half of the "first
      // frame is key=0" loop -- the capture is forced to start a new chain at
      // a new session and after every encoder rebuild, and if a delta still
      // slips through here it is never silently discarded.
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe();
      if (!push) {
        send_empty_frame(transport, session, frame->width, frame->height,
                         false);
      }
      return;
    }
    if (outcome == frame_send_outcome::refused) {
      // The transport refused the frame: its channel is full, or the session
      // is gone. Advancing anyway would tell the next tick that the viewer is
      // up to date when it is now one delta behind, and every later frame
      // would build on a picture it never applied. Start over from a keyframe
      // instead -- the sender's queue is part of the recovery loop.
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        static uint64_t last_log_ms = 0;
        static int refused = 0;
        ++refused;
        const uint64_t now = now_ms();
        if (now - last_log_ms >= 1000) {
          std::fprintf(stderr,
                       "host: stream refused viewer=%u count=%d codec=%u "
                       "key=%d size=%zu seq=%u\n",
                       session->id, refused,
                       static_cast<unsigned>(frame->codec),
                       frame_is_keyframe_for(session, *frame) ? 1 : 0,
                       frame->av1_payload.size(), seq);
          last_log_ms = now;
          refused = 0;
        }
      }
      if (opt.capture) opt.capture->set_switch_inhibited(true);
      session->has_image = false;
      session->last_capture_seq = -1;
      ask_keyframe();
      return;
    }
    session->last_capture_seq = seq;
    if (session->frame_ack) {
      // The viewer now owes a paint for this picture (issue #509): the count of
      // these is what /api/stats reports as inflight_frames.
      viewer_note_sent(session->unacked_sent, seq);
      session->unpainted_sent_frames =
          static_cast<int>(session->unacked_sent.size());
    }
    if (frame_is_keyframe_for(session, *frame)) session->has_image = true;
    ++seq;
  }
}

/// Sends the per-cell capture sequence map to a client that advertised
/// `seq_clock`. Compared with what the client received, it names the exact
/// cells a lost or skipped frame left stale, with no timestamp window and no
/// extra round trip. Throttled so a polling client does not flood the link
/// while the screen is static.
void send_tile_seq(session_transport* transport,
                   const std::shared_ptr<session_info>& session,
                   const session_options& opt) {
  if (!session->seq_clock || !session->has_image || !opt.capture) return;
  const uint64_t now_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  if (session->last_seq_ms != 0 && now_ms - session->last_seq_ms < 100) {
    return;
  }
  std::vector<uint8_t> map;
  if (!opt.capture->tile_seq(map)) return;
  session->last_seq_ms = now_ms;
  // Neighbouring cells usually share a sequence, so deflate shrinks the map
  // several-fold; the client inflates it before comparing. The whole map is
  // one packet on purpose: a client checks every block at once and asks only
  // for the ones it is missing.
  const std::vector<uint8_t>* payload = &map;
  std::vector<uint8_t> packed;
  uint16_t flags = 0;
  if (compression_available()) {
    std::string deflate_error;
    if (deflate_buffer(map.data(), map.size(), 1, packed, deflate_error) &&
        !packed.empty() && packed.size() < map.size()) {
      payload = &packed;
      flags = protocol::kPacketFlagCompressed;
    }
  }
  std::vector<uint8_t> bytes;
  std::string error;
  if (!protocol::encode_packet_into(
          bytes, static_cast<uint8_t>(protocol::packet_type::tile_seq), flags,
          session->id, 0, epoch_us(), payload->data(), payload->size(),
          error)) {
    return;
  }
  transport->send_binary(transport_channel::video, bytes.data(), bytes.size());
}

#if MOLINK_HAVE_WEBRTC
/// Sends one WebRTC signaling message to the browser over the session socket.
/// The signaling itself never moves to the data channel: it is what brings
/// that channel up.
static void post_rtc_signal(std::function<void(std::function<void()>)> post,
                     std::shared_ptr<session_registry> registry,
                     uint32_t id, const char* type, const std::string& sdp,
                     const std::string& candidate, const std::string& mid) {
  if (!post) return;
  post([registry, id, type = std::string(type), sdp, candidate, mid] {
    const std::shared_ptr<session_info> session = registry->find(id);
    if (!session) return;
    const std::shared_ptr<session_transport> transport = session->transport.lock();
    if (!transport) return;
    uvcpp_json j;
    if (type == "ice") {
      j["type"] = "rtc-ice";
      j["candidate"] = candidate;
      j["mid"] = mid;
    } else {
      j["type"] = "rtc-" + type;
      j["sdp"] = sdp;
    }
    send_json(transport.get(), j);
  });
}
#endif

/// Whether this host can fill the WebRTC video track right now.
///
/// The track carries one H.264 codec (`rtc_session` adds it in the SDP), so a
/// host without an H.264 stream encoder -- no NVENC, no software fallback --
/// can connect the peer and then never send a picture. Saying so up front is
/// what keeps the page on tiles instead of a black canvas it cannot explain.
bool host_can_encode_h264_stream() {
  for (const video_encoder_backend& backend : video_encoder_backends()) {
    if (backend.available && backend.h264_stream) return true;
  }
  return false;
}

void send_welcome(session_transport* transport, const session_info& session,
                  const session_options& opt,
                  const std::string& resume_token) {
  const std::shared_ptr<const captured_frame> frame =
      opt.capture ? opt.capture->latest() : nullptr;

  uvcpp_json j;
  j["type"] = "welcome";
  j["session"] = session.public_id;
  j["session_id"] = session.id;
  // What this viewer may do, as additive booleans. Old clients ignore the
  // object; the same bits gate the controls they already know.
  j["capabilities"] = capabilities_json(session.capabilities);
  j["capabilities_mask"] = session.capabilities;
  // What the host registered from this viewer's hello. The fields are the
  // session's own flags, so a non-desktop intent (video stripped) or the
  // clipboard kill switch shows up here as the host will act, not as the
  // viewer claimed. The page still advertises in hello; this echo lets it see
  // the registration instead of assuming the two agree.
  viewer_capabilities registered;
  registered.seq_clock = session.seq_clock;
  registered.tile_deflate = session.tile_deflate;
  registered.video_push = session.push_enabled;
  registered.h264 = session.h264_stream;
  registered.vp9 = session.vp9_stream;
  registered.vp8 = session.vp8_stream;
  registered.av1 = session.av1;
  registered.av1_stream = session.av1_stream;
  registered.webrtc = session.webrtc;
  registered.clipboard_stream = session.clipboard_stream;
  registered.clipboard_pull = session.clipboard_pull;
  registered.clipboard_ack = session.clipboard_ack;
  registered.audio_opus = session.audio_opus;
  j["viewer_capabilities"] = viewer_capabilities_json(registered);
  // The channel set this session may actually use, after intersecting the
  // viewer's hello with what this host serves. A viewer that sent no list gets
  // every host channel and `channels_declared=false`; a newer viewer that
  // asked for a subset sees exactly the subset it got, so it can hide the
  // controls for a channel the host will never send.
  {
    uvcpp_json channels;
    uvcpp_json requested;
    for (uint32_t index = 0; index < protocol::channel_count; ++index) {
      const auto channel = static_cast<protocol::session_channel>(index);
      channels[protocol::channel_name(channel)] =
          protocol::channel_enabled(session.channels, channel);
      requested[protocol::channel_name(channel)] =
          protocol::channel_enabled(session.channels_requested, channel);
    }
    j["channels"] = channels;
    j["channels_declared"] = session.channels_declared;
    // What the viewer asked for versus what the host will carry. Only a
    // declared list can have a refusal: an undeclared hello keeps the legacy
    // default, and the host's own gates are not the viewer's loss.
    j["channels_requested"] = requested;
    uvcpp_json refused = uvcpp_json::array();
    if (session.channels_declared) {
      for (const std::string& name : protocol::channel_refused_names(
               session.channels_requested, session.channels)) {
        refused.push_back(name);
      }
    }
    j["channels_refused"] = std::move(refused);
  }
  if (!resume_token.empty()) j["session_token"] = resume_token;
  j["protocol"] = protocol::kProtocolVersion;
  // What the viewer said it speaks, before any compatibility judgement.
  // 0 = the hello predates the field or its value was unreadable; every such
  // session is treated as version 1, which is what those clients send.
  j["viewer_protocol"] = session.viewer_protocol;
  j["service"] = MOLINK_CORE_SERVICE;
  j["version"] = opt.version;
  // Echo the purpose so a page can tell a desktop session from a files/chat/
  // terminal one. The host has already stripped the video fields below for a
  // non-desktop intent.
  j["intent"] = session_intent_name(session.intent);
  // The viewer may report its own paint health; the host uses it to send less
  // detail when the client, not the encoder, is the limit.
  // The host resolves "auto" from the viewers' painted rate; an older
  // core needs the client to pick a concrete tier instead.
  j["auto_quality"] = true;
  j["viewer_stats"] = true;
  // The host can drive the frame clock itself. A client that advertises
  // `video_push` in hello stops polling `request-frame`; clients that never
  // ask keep the pull path, which stays the compatibility default.
  j["video_push"] = true;
  // The host understands `viewer-frames`. A page must not send painted-frame
  // acknowledgements to an older core: it answers an unknown type with an
  // error, and one error per painted frame would flood the session.
  j["frame_ack"] = true;
  // The host can deflate tile frames on the send path. A viewer that
  // advertised `tile_deflate` in hello gets compressed tile payloads; every
  // other client keeps the raw/interleaved frames it always received.
  // `--no-compress` and the `raw` quality preset turn it off host-wide too,
  // so do not offer a capability the send path is configured to refuse.
  j["tile_deflate"] =
      compression_available() && opt.tile_compress_allowed &&
      (!opt.capture || opt.capture->tile_compress_allowed());
  // The host can encode a low-delay H.264 stream on the GPU as well. A viewer
  // that advertises `h264_stream` in hello gets one when not every viewer can
  // decode AV1; clients that do not ask never see it.
  j["h264_stream"] = true;
  // Which low-delay stream codecs this host can actually encode right now.
  // The page offers only these in the session toolbar (intersected with what
  // it can decode); "auto" keeps the hardware-first order.
  {
    bool av1 = false;
    bool h264 = false;
    bool vp9 = false;
    bool vp8 = false;
    for (const video_encoder_backend& backend : video_encoder_backends()) {
      if (!backend.available) continue;
      av1 = av1 || backend.av1_stream;
      h264 = h264 || backend.h264_stream;
      vp9 = vp9 || backend.vp9_stream;
      vp8 = vp8 || backend.vp8_stream;
    }
    // Only what this viewer can actually decode as well: the toolbar must not
    // offer a codec the host can encode but the viewer cannot take. (AV1 goes
    // through the local core's proxy, so `av1_stream` is the proxy's answer.)
    // Toolbar order follows the preference order: AV1 > VP9 > VP8 > H.264.
    //
    // "tiles" is the explicit "never stream" choice and is the only entry in
    // tiles mode. Stream mode never shows it. Auto advertises both: the
    // stream encoders it may switch to and "tiles" for the still-screen
    // fallback.
    const std::string video_mode =
        opt.auth ? opt.auth->settings().video_mode : std::string("tiles");
    stream_codec_capabilities host_caps;
    host_caps.av1 = av1;
    host_caps.vp9 = vp9;
    host_caps.vp8 = vp8;
    host_caps.h264 = h264;
    stream_codec_capabilities viewer_caps;
    viewer_caps.av1 = session.av1_stream;
    viewer_caps.vp9 = session.vp9_stream;
    viewer_caps.vp8 = session.vp8_stream;
    viewer_caps.h264 = session.h264_stream;
    j["stream_codecs"] = uvcpp_json::array();
    for (const std::string& codec :
         advertised_stream_codecs(video_mode, host_caps, viewer_caps)) {
      j["stream_codecs"].push_back(codec);
    }
    // What this viewer advertised but this host cannot encode. The page then
    // says "AV1 unavailable here" instead of silently pinning a lower rung:
    // a viewer that probes AV1 first would otherwise read the shorter toolbar
    // as its own decoding failure.
    j["codecs_refused"] = uvcpp_json::array();
    for (const std::string& codec :
         refused_stream_codecs(host_caps, viewer_caps)) {
      j["codecs_refused"].push_back(codec);
    }
    // An explicit encoder that this host cannot run (or this viewer cannot
    // decode) is reported up front. The page shows the named encoder as
    // unavailable instead of letting the picture sit on tiles with no reason.
    const std::string preference =
        opt.auth ? opt.auth->settings().stream_codec : std::string("auto");
    bool codec_available = true;
    if (preference == "av1") {
      codec_available = host_caps.av1 && viewer_caps.av1;
    } else if (preference == "h264") {
      codec_available = host_caps.h264 && viewer_caps.h264;
    } else if (preference == "vp9") {
      codec_available = host_caps.vp9 && viewer_caps.vp9;
    } else if (preference == "vp8") {
      codec_available = host_caps.vp8 && viewer_caps.vp8;
    } else if (preference == "tiles" || preference == "auto") {
      codec_available = true;
    } else {
      codec_available = false;
    }
    j["codec_available"] = codec_available;
  }
  j["codec_preference"] =
      opt.auth ? opt.auth->settings().stream_codec : std::string("auto");
  // Host-global video path (stream / tiles). The native shell shows the same
  // switch the web's preferences panel offers.
  j["video_mode"] =
      opt.auth ? opt.auth->settings().video_mode : std::string("tiles");
  // The host's own avatar (a `preset:*` key or a small data URL), so a native
  // viewer can show the same picture the directory does.
  j["avatar"] = opt.auth ? opt.auth->settings().avatar : std::string();
  // WebRTC (Phase 4): the host can offer an H.264 video track the browser
  // decodes natively. Only advertised when this build carries the media stack
  // *and* an H.264 stream encoder exists: without the encoder the peer comes
  // up and never receives a picture, which the page would show as a black
  // canvas with no reason. Tiles stay the honest answer there.
  j["webrtc"] = rtc_track_usable(MOLINK_HAVE_WEBRTC != 0,
                                 host_can_encode_h264_stream());
#if MOLINK_HAVE_WEBTRANSPORT
  // The browser opens a WebTransport session on its own port, pinning the
  // short-lived certificate by hash instead of trusting a CA.
  if (opt.webtransport_available && opt.webtransport_available->load() &&
      opt.network && !opt.webtransport_fingerprint.empty()) {
    j["webtransport"]["port"] = opt.network->webtransport_port.load();
    j["webtransport"]["sha256"] = opt.webtransport_fingerprint;
  }
#endif
  // The browser builds its RTCPeerConnection with the same ICE servers the
  // host's peer uses, so both sides gather on the same paths.
  j["ice_servers"] = uvcpp_json::array();
  if (const char* stun = std::getenv("MOLINK_STUN_HOST");
      stun != nullptr && *stun != '\0') {
    j["ice_servers"].push_back(std::string("stun:") + stun + ":3478");
  }
  if (const char* turn = std::getenv("MOLINK_TURN_URL");
      turn != nullptr && *turn != '\0') {
    j["ice_servers"].push_back(turn);
  }
  // `transport` stays the wire protocol for older clients; `transport_path`
  // is the orthogonal axis (direct / p2p / relay), so a relayed QUIC session
  // reads as path=relay, protocol=quic.
  j["transport"] = transport->name();
  j["transport_path"] = transport->path();
  {
    std::vector<diag_field> fields;
    fields.push_back({"peer", session.peer_ip});
    fields.push_back({"session_id", session.public_id});
    fields.push_back({"proto", transport->name()});
    fields.push_back({"path", transport->path()});
    fields.push_back({"version", opt.version});
    diag().log(diag_level::info, "session.welcome", std::string(), fields);
  }
  // The host's alternatives, not just the protocol this session happened to
  // use: a QUIC session still has the WebSocket door for older clients.
  j["transports"] = uvcpp_json::array();
  j["transports"].push_back("websocket");
  if (opt.quic_available && opt.quic_available->load()) {
    j["transports"].push_back("quic");
  }
  if (opt.tcp_available && opt.tcp_available->load()) {
    j["transports"].push_back("tcp");
  }
  if (opt.http3_available && opt.http3_available->load()) {
    j["transports"].push_back("http3");
  }
  if (opt.http2_available) {
    j["transports"].push_back("http2");
  }
  const int web_port = opt.bound_port ? opt.bound_port->load() : 0;
  j["transport_ports"]["web"] = web_port;
  if (opt.network) {
    j["transport_ports"]["http3"] = opt.network->http3_port.load();
    j["transport_ports"]["quic"] = opt.network->quic_port.load();
    j["transport_ports"]["webtransport"] = opt.network->webtransport_port.load();
    j["transport_ports"]["tcp_data"] = opt.network->tcp_data_port.load();
    j["transport_ports"]["udp_data"] = opt.network->udp_port.load();
  }
  if (opt.capture) {
    const std::vector<display_info> displays = opt.capture->displays();
    if (!displays.empty()) {
      j["displays"] = uvcpp_json::array();
      for (const display_info& display : displays) {
        j["displays"].push_back(display_json(display));
      }
      j["display_index"] = opt.capture->current_display();
      const display_info current = opt.capture->current_display_info();
      if (opt.input && current.input_width > 0 && current.input_height > 0) {
        opt.input->set_display_rect(current.x, current.y, current.input_width,
                                    current.input_height);
      }
    }
  }
  j["tiles"]["codec"] = frame ? codec_name(frame->codec) : "bgra";
  j["tiles"]["quality"] =
      opt.capture ? quality_mode_name(opt.capture->quality()) : "balanced";
  // The toolbar sliders: their current values, so the page opens with what the
  // host is actually encoding instead of guessing from the preset.
  if (opt.capture) {
    const int rate_mode = opt.capture->stream_rate_mode_value();
    j["stream"]["qp"] = opt.capture->stream_qp();
    j["stream"]["bitrate_kbps"] = opt.capture->stream_bitrate_kbps();
    j["stream"]["rate_mode"] =
        rate_mode == 1 ? "cq" : (rate_mode == 2 ? "cbr" : "auto");
    j["stream"]["format"] = tile_format_name(opt.capture->quality_format());
    j["stream"]["format_custom"] = opt.capture->stream_format_override() >= 0;
    j["stream"]["fps"] = opt.capture->target_fps();
  }
  j["tiles"]["screen_w"] = frame ? frame->width : 0;
  j["tiles"]["screen_h"] = frame ? frame->height : 0;
  j["tiles"]["tile_w"] = frame ? frame->tile_w : 0;
  j["tiles"]["tile_h"] = frame ? frame->tile_h : 0;
  j["tiles"]["tile_size"] = opt.tile_size;
  j["tiles"]["backend"] = opt.capture ? opt.capture->backend() : "none";
  j["tiles"]["synthetic"] = opt.capture ? !opt.capture->is_real() : true;
  // `synthetic` says the picture is not the real desktop but not why: a host
  // started with --no-capture, a macOS host without the screen-recording grant
  // and a Wayland portal that refused all answer the same name. The page's
  // first-frame watchdog used to guess between those ("locked, not allowed, or
  // busy"); the host's own reason travels with the welcome so it can say the
  // right one. Absent when capture is native — the field explains a fallback,
  // it is not a permanent status line.
  if (!opt.capture_note.empty()) j["capture_note"] = opt.capture_note;
  // Wayland's portal composites the host pointer into the stream. The page
  // hides its own cursor then, otherwise two arrows would fight over the
  // same position.
  j["tiles"]["embedded_cursor"] =
      opt.capture ? opt.capture->embedded_cursor() : false;
  // False by default: the viewer keeps its own cursor, which follows input
  // without waiting for a frame.
  j["tiles"]["remote_cursor"] =
      opt.capture ? opt.capture->remote_cursor() : false;
  // Clients use this to offer the resolution menu only where it can work.
  j["tiles"]["can_set_display_mode"] =
      opt.capture && opt.capture->supports_display_mode();
  j["input"] = opt.input != nullptr && opt.input->available() &&
               has_capability(session.capabilities, capability::input);
  j["input_backend"] = opt.input ? opt.input->backend() : "none";
  // Relative pointer motion (pointer lock) needs a backend with a real
  // relative API; a host that can only position the pointer absolutely would
  // answer every `rel` event with `input_unavailable`, so the viewer hides the
  // capture toggle instead of offering a switch that cannot work.
  j["input_relative"] = opt.input != nullptr && opt.input->available() &&
                        opt.input->relative_motion() &&
                        has_capability(session.capabilities, capability::input);
  j["call"] = opt.voice != nullptr &&
              has_capability(session.capabilities, capability::audio);
  if (opt.audio && opt.audio->available() &&
      has_capability(session.capabilities, capability::audio)) {
    const audio_format format = opt.audio->format();
    // The codec is per session: the same hub serves PCM to an older viewer and
    // Opus to one that advertised a decoder. Naming it here means the page
    // never has to sniff the first packet.
    const bool opus = session.audio_opus && opt.audio->opus_available();
    j["audio"] = true;
    // Which capture backend feeds the loopback, the same name `/healthz`
    // reports as `services.audio` and the stats panel shows. `input_backend`
    // and `clipboard_backend` already travel with the welcome; a viewer that
    // wants to name the recorder no longer has to query /api/stats.
    j["audio_backend"] = opt.audio->backend();
    // The profile the hub is encoding at (high/balanced/low). The viewer's
    // audio tooltip names it next to the backend, and a live change follows
    // through the audio resume marker; older hosts omit the field.
    j["audio_quality"] = opt.audio->quality();
    j["audio_format"]["sample_rate"] = format.sample_rate;
    // `rate` is the name the page reads first; sample_rate stays for older
    // clients that already know the field.
    j["audio_format"]["rate"] = format.sample_rate;
    j["audio_format"]["channels"] = format.channels;
    j["audio_format"]["bits"] = format.bits;
    j["audio_format"]["codec"] = opus ? "opus" : "pcm";
    if (opus) {
      j["audio_format"]["bitrate"] = opt.audio->opus_bitrate();
      j["audio_format"]["frame_ms"] = 20;
    }
  } else {
    j["audio"] = false;
    // The audio hub is built once at startup; no hub means this host cannot
    // record loopback at all, and `audio_note` says why. Absent when the
    // session simply was not granted the audio capability — that is a
    // per-session choice, not a host that lacks sound.
    if ((opt.audio == nullptr || !opt.audio->available()) &&
        !opt.audio_note.empty()) {
      j["audio_note"] = opt.audio_note;
    }
  }
  const bool clipboard_allowed =
      has_capability(session.capabilities, capability::clipboard_read) ||
      has_capability(session.capabilities, capability::clipboard_write);
  const bool clipboard_ready = opt.clipboard != nullptr &&
                               opt.clipboard->available() && clipboard_allowed;
  j["clipboard"] = clipboard_ready;
  j["clipboard_backend"] = opt.clipboard ? opt.clipboard->backend() : "none";
  // The host can publish and read `text/html` next to the plain text, so a
  // `clipboard` get may come back with an `html` field. Old viewers ignore it.
  j["clipboard_html"] = clipboard_ready && opt.clipboard != nullptr &&
                        opt.clipboard->supports_rich_text();
  // The host can serve a viewer's `clipboard-pull` range requests: files the
  // host user copied can be pasted on the viewer's machine without staging
  // them there first.
  j["clipboard_pull"] = clipboard_ready &&
                        has_capability(session.capabilities,
                                       capability::clipboard_read);
  const bool nested_rdp = opt.clipboard != nullptr && opt.clipboard->nested_rdp();
  j["clipboard_nested_rdp"] = nested_rdp;
  // Delayed file rendering: the viewer may send descriptors and let the host
  // fetch the bytes on the first paste. Clients that do not ask keep uploading
  // eagerly. The limits are advisory; the host enforces them too.
  j["clipboard_lazy"] = clipboard_ready &&
                        opt.clipboard != nullptr &&
                        opt.clipboard->supports_lazy_files();
  j["clipboard_lazy_files"] = static_cast<uint64_t>(kMaxLazyFiles);
  j["clipboard_lazy_bytes"] = static_cast<uint64_t>(kMaxLazyBytes);
  // Negotiated, not merely supported: both sides must be able to stream. A
  // client that did not advertise it in hello keeps the eager upload path.
  j["clipboard_stream"] = clipboard_ready &&
                          opt.clipboard != nullptr &&
                          opt.clipboard->supports_lazy_files() &&
                          session.clipboard_stream;
  // Capability-gated feature switches the newer clients use to hide controls
  // instead of discovering the refusal by clicking.
  j["chat"] = has_capability(session.capabilities, capability::chat);
  j["logs"] = has_capability(session.capabilities, capability::logs);
  j["files"] =
      has_capability(session.capabilities, capability::files_read) ||
      has_capability(session.capabilities, capability::files_write);
  j["device_id"] = opt.device_id;
  if (!opt.cert_fingerprint.empty()) {
    j["tls_fingerprint"] = opt.cert_fingerprint;
  }
  // e2e: direct TLS to this host's certificate (WSS, or QUIC which is always
  // TLS); relay: the directory's outer TLS only; none: plain direct/LAN or raw
  // P2P control.
  const std::string transport_name = transport->name();
  const std::string transport_path = transport->path();
  std::string security = "none";
  if (transport_path == "relay") {
    security = "relay";
  } else if (transport_name == "quic" || transport_name == "http3" ||
             transport_name == "tcp" ||
             (opt.tls_enabled && transport_name == "websocket")) {
    security = "e2e";
  }
  j["security"] = security;
  std::string welcome_name = opt.device_name;
  if (opt.auth) {
    const app_settings current = opt.auth->settings();
    if (!current.device_name.empty()) welcome_name = current.device_name;
  }
  j["device_name"] = welcome_name;
  if (!intent_wants_video(session.intent)) {
    // A files/chat/terminal page has no picture to paint. Say so explicitly
    // instead of advertising a stream it will never request: no push clock,
    // no decoders, no input, no audio, and a synthetic (empty) tile surface.
    j["video_push"] = false;
    j["h264_stream"] = false;
    j["stream_codecs"] = uvcpp_json::array();
    j["input"] = false;
    j["audio"] = false;
    j["call"] = false;
    j["tiles"]["codec"] = "bgra";
    j["tiles"]["screen_w"] = 0;
    j["tiles"]["screen_h"] = 0;
    j["tiles"]["synthetic"] = true;
  }
  send_json(transport, j);
}

}  // namespace

session_controller::session_controller(
    std::shared_ptr<session_registry> registry,
    std::shared_ptr<session_transport> transport, session_options options)
    : registry_(std::move(registry)),
      transport_(std::move(transport)),
      options_(std::move(options)) {}

session_controller::~session_controller() = default;

void session_controller::update_file_retry_timer() {
  // `has_transfers` keeps the tick alive for a transfer that is simply waiting
  // for the viewer's next pull; otherwise an abandoned download would never
  // reach the idle reclaim in retry_pending().
  if (!files_->has_pending() && !files_->has_transfers()) {
    if (file_retry_timer_) file_retry_timer_->stop();
    return;
  }
  if (file_retry_timer_) {
    if (file_retry_timer_->is_active()) return;
  } else if (options_.loop) {
    auto timer = std::make_unique<uvcpp::uvcpp_timer>(options_.loop);
    if (timer->init() == 0) file_retry_timer_ = std::move(timer);
  }
  auto weak = weak_from_this();
  constexpr auto interval = file_transfer::kRetryIntervalMs;
  if (!file_retry_timer_ || file_retry_timer_->start(
          [weak](uvcpp::uvcpp_timer* timer) {
            if (auto self = weak.lock()) {
              self->files_->retry_pending();
              if (!self->files_->has_pending() &&
                  !self->files_->has_transfers()) {
                timer->stop();
              }
            }
          }, interval, interval) != 0) {
    files_->fail_pending();
  }
}

void session_controller::start_held_key_scan() {
  if (!options_.input || !options_.loop || held_scan_timer_) return;
  auto timer = std::make_unique<uvcpp::uvcpp_timer>(options_.loop);
  if (timer->init() != 0) return;
  auto weak = weak_from_this();
  if (timer->start(
          [weak](uvcpp::uvcpp_timer*) {
            if (auto self = weak.lock()) self->expire_held_keys();
          },
          kHeldKeyScanMs, kHeldKeyScanMs) != 0) {
    return;
  }
  held_scan_timer_ = std::move(timer);
}

void session_controller::expire_held_keys() {
  if (!options_.input) return;
  const std::vector<input_event> expired =
      held_keys_.expire(now_ms(), kHeldKeyTimeoutMs);
  for (const input_event& event : expired) {
    const input_injector::status status = options_.input->key(event.code, false);
    diag().log(status == input_injector::status::ok ? diag_level::info
                                                    : diag_level::warn,
               "input.release", "held modifier expired",
               {{"code", event.code}, {"reason", "timeout"}});
  }
}

void session_controller::sync_input_rect() {
  if (!options_.capture || !options_.input) return;
  const display_info display = options_.capture->current_display_info();
  if (!input_rect_.update(display.x, display.y, display.input_width,
                          display.input_height)) {
    return;
  }
  options_.input->set_display_rect(display.x, display.y, display.input_width,
                                   display.input_height);
  // Resolution changes must be visible in the log: a click that lands at the
  // old offset is otherwise very hard to attribute. The scale is what the
  // viewer divides by when the desktop is not 1:1.
  char scale[16] = {};
  std::snprintf(scale, sizeof(scale), "%.3f", display.scale);
  diag().log(diag_level::info, "input.rect", "input.rect updated",
             {{"w", std::to_string(display.input_width)},
              {"h", std::to_string(display.input_height)},
              {"x", std::to_string(display.x)},
              {"y", std::to_string(display.y)},
              {"scale", scale}});
}

void session_controller::send_lazy_offer_reply(bool ok, bool stream,
                                               const std::string& message,
                                               bool compat) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport) return;
  uvcpp_json out;
  out["type"] = "file";
  out["action"] = "clipboard-offer";
  out["ok"] = ok;
  out["lazy"] = ok;
  // True when the host will fetch byte ranges instead of asking for an
  // upload. The page then keeps answering `fetch` and never uploads.
  out["stream"] = ok && stream;
  // Legacy escape hatch: an older host used this to say that an inner RDP
  // session could not render a delayed offer. Current hosts accept the offer
  // and stream ranges through the OLE data object even when mstsc owns the
  // clipboard, so `compat` is never sent any more; the field stays understood
  // by the client for compatibility with old cores.
  if (compat) out["compat"] = true;
  if (!ok) {
    out["message"] = message;
    diag().log(diag_level::warn, "clipboard.offer-rejected", message,
               {{"peer", transport->peer_ip()},
                {"mode", stream ? "stream" : "eager"}});
  }
  send_json(transport.get(), out);
}

void session_controller::request_lazy_range(std::size_t index, uint32_t id,
                                            uint64_t offset,
                                            uint32_t length) {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  std::shared_ptr<remote_file_source> source = stream_source_;
  const auto fail = [&source](uint32_t request_id, uint64_t at) {
    if (source) source->note_range(request_id, 1, at, nullptr, 0);
  };
  // A posted request can outlive its read or its offer; do not ask the
  // viewer for bytes nothing is waiting on.
  if (!source || index >= source->size() || !source->has_pending(id)) {
    return;
  }
  if (!transport || !session || !session->authenticated || !options_.lazy ||
      !options_.lazy->active_for(session->id)) {
    fail(id, offset);
    return;
  }
  const lazy_clipboard_file& file = source->files()[index];
  uvcpp_json out;
  out["type"] = "file";
  out["action"] = "fetch";
  out["id"] = static_cast<uint64_t>(id);
  // `index` is not part of the essential contract (name would identify the
  // file), but two folders can contribute the same base name in one selection.
  out["index"] = static_cast<uint64_t>(index);
  out["name"] = file.name;
  out["offset"] = offset;
  out["length"] = static_cast<uint64_t>(length);
  send_json(transport.get(), out);
}

void session_controller::request_lazy_file(std::size_t index) {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  std::shared_ptr<lazy_blob_source> source = lazy_source_;
  if (!source || index >= source->size()) {
    if (source) source->note_failed(index);
    return;
  }
  if (!transport || !session || !session->authenticated || !options_.lazy ||
      !options_.lazy->active_for(session->id)) {
    source->note_failed(index);
    return;
  }
  const lazy_clipboard_file& file = source->files()[index];
  uvcpp_json out;
  out["type"] = "file";
  out["action"] = "clipboard-fetch";
  out["index"] = static_cast<uint64_t>(index);
  out["tag"] = lazy_tag_base_ + static_cast<int>(index);
  out["name"] = file.name;
  out["size"] = file.size;
  send_json(transport.get(), out);
}

void session_controller::on_upload_event(int tag,
                                         file_transfer::upload_event event,
                                         uint32_t id, uint64_t received,
                                         uint64_t size,
                                         const std::string& path) {
  (void)id;
  (void)size;
  std::shared_ptr<lazy_blob_source> source = lazy_source_;
  if (!source) return;
  const int index = tag - lazy_tag_base_;
  if (index < 0 || static_cast<std::size_t>(index) >= source->size()) return;
  switch (event) {
    case file_transfer::upload_event::accepted:
      break;
    case file_transfer::upload_event::progress:
      source->note_progress(static_cast<std::size_t>(index), received);
      break;
    case file_transfer::upload_event::failed:
      diag().log(diag_level::warn, "clipboard.upload", "file failed",
                 {{"index", std::to_string(index)},
                  {"received", std::to_string(received)},
                  {"bytes", std::to_string(size)}});
      source->note_failed(static_cast<std::size_t>(index));
      break;
    case file_transfer::upload_event::done: {
      diag().log(diag_level::info, "clipboard.upload", "file rendered",
                 {{"index", std::to_string(index)},
                  {"bytes", std::to_string(received)},
                  {"path", path}});
      source->note_done(static_cast<std::size_t>(index), path);
      // The host is about to put a real path on CF_HDROP for this viewer.
      // Suppress the watcher for this session so the list is not announced
      // straight back; another active viewer may still receive it.
      if (!path.empty()) {
        const std::shared_ptr<session_info> owner = session_.lock();
        if (owner) clipboard_mark_files_written(owner->id, {path});
      }
      // Tell the originating viewer which host paths were materialised, so
      // its reverse clipboard sync suppresses the echo instead of downloading
      // its own files back (the source of the (1)(2) loop).
      std::shared_ptr<session_transport> transport = transport_;
      if (transport && !path.empty()) {
        uvcpp_json out;
        out["type"] = "file";
        out["action"] = "clipboard-rendered";
        out["paths"] = uvcpp_json::array();
        out["paths"].push_back(path);
        send_json(transport.get(), out);
      }
      break;
    }
  }
}

bool session_controller::start(const std::string* initial_token) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport) return false;
  const std::string peer_ip = transport->peer_ip();
  {
    std::vector<diag_field> fields;
    fields.push_back({"peer", peer_ip});
    fields.push_back({"port", std::to_string(transport->peer_port())});
    fields.push_back({"proto", transport->name()});
    fields.push_back({"path", transport->path()});
    diag().log(diag_level::info, "session.connect", std::string(), fields);
  }
  // Which carrier control and file traffic actually use. The video path is
  // deliberately separate and is not reported here.
  const dataplane::decision plane = dataplane::choose(
      {transport->data_carrier(), transport->data_carrier_path(),
       transport->is_open()},
      {options_.quic_available && options_.quic_available->load(),
       options_.http3_available && options_.http3_available->load()});
  {
    std::vector<diag_field> fields;
    fields.push_back({"transport", plane.label});
    fields.push_back({"protocol", transport->data_carrier()});
    fields.push_back({"path", transport->data_carrier_path()});
    fields.push_back({"carrier", plane.carrier_kind == dataplane::kind::quic
                                    ? "quic"
                                    : "fallback"});
    if (!plane.reason.empty()) fields.push_back({"reason", plane.reason});
    diag().log(diag_level::info, "session.transport", std::string(), fields);
    if (!plane.reason.empty()) {
      // One line of prose, next to the structured fields: this is what a
      // console reader sees when QUIC was expected but the session fell back.
      diag().log(diag_level::info, "session.transport.fallback",
                 dataplane::reason_text(plane.reason),
                 {{"reason", plane.reason},
                  {"transport", plane.label},
                  {"peer", peer_ip}});
    }
  }
  // The same line on stderr, where the host console and the ready log look
  // for it. Deliberately plain: `session transport=<label>` is the contract
  // the probe greps for.
  std::fprintf(stderr, "session transport=%s path=%s protocol=%s\n",
               plane.label.c_str(), transport->data_carrier_path(),
               transport->data_carrier());
  if (!plane.reason.empty()) {
    std::fprintf(stderr, "session transport.fallback reason=%s (%s)\n",
                 plane.reason.c_str(), dataplane::reason_text(plane.reason));
  }

  // Earliest possible rejection: the peer address is known before the hello
  // is read. Loopback is always allowed and an empty list restricts nothing.
  // The list is read live, so a change takes effect on the next connection;
  // established sessions are never dropped by an allowlist edit.
  if (options_.auth) {
    const app_settings settings = options_.auth->settings();
    if (!allowlist_allows_text(settings.ip_allowlist, peer_ip)) {
      diag().log(diag_level::warn, "session.reject",
                 "peer address is not in the IP allowlist",
                 {{"reason", "allowlist"}, {"peer", peer_ip}});
      send_error(transport.get(), "ip_not_allowed",
                 "this address is not in the host's IP allowlist");
      close_transport(transport_close::policy, "address not allowed");
      return false;
    }
  }

  if (options_.lock) {
    const int delay = options_.lock->attempt_delay(peer_ip);
    if (delay != 0) {
      const bool banned = delay < 0;
      send_error(transport.get(), banned ? "ip_banned" : "too_many_attempts",
                 banned ? "this address is blocked"
                        : "too many failed attempts; wait before trying again");
      close_transport(transport_close::policy,
                       banned ? "ip banned" : "too many attempts");
      return false;
    }
  }

  session_registry::add_status add_status = session_registry::add_status::ok;
  const std::shared_ptr<session_info> session =
      registry_->add(transport, &add_status);
  if (!session) {
    const char* scope =
        add_status == session_registry::add_status::global_unauthenticated_limit
            ? "global"
            : "ip";
    diag().log(diag_level::warn, "session.reject",
               "unauthenticated connection limit reached",
               {{"reason", "limit"},
                {"scope", scope},
                {"peer", peer_ip},
                {"limit",
                 add_status ==
                         session_registry::add_status::per_ip_unauthenticated_limit
                     ? std::to_string(session_registry::kMaxUnauthenticatedPerIp)
                     : std::to_string(session_registry::kMaxUnauthenticated)}});
    send_error(transport.get(), "connection_limit",
               "too many pending connections; try again later");
    close_transport(transport_close::policy, "connection limit");
    return false;
  }
  session_ = session;
  session->controller = shared_from_this();
  // The host-wide policy is the starting point. An access request approved
  // with a specific preset replaces this mask for that one session.
  const std::string access_policy =
      options_.auth ? options_.auth->settings().access_policy : "full";
  registry_->set_capabilities(session->id,
                              capabilities_for_policy(access_policy));

  // Install handlers before the first message so a fast client cannot race its
  // hello. The weak capture keeps the controller from owning its transport.
  std::weak_ptr<session_controller> weak = weak_from_this();
  files_ = std::make_unique<file_transfer>(
      [weak](std::string text) {
        if (auto self = weak.lock()) self->send_json_string(text);
      },
      [weak](uint32_t id, uint64_t offset, const uint8_t* data,
             std::size_t len) {
        if (auto self = weak.lock()) {
          return self->send_file_chunk(id, offset, data, len);
        }
        return false;
      });
  files_->watch_uploads(
      [weak](int tag, file_transfer::upload_event event, uint32_t id,
             uint64_t received, uint64_t size, const std::string& path) {
        if (auto self = weak.lock()) {
          self->on_upload_event(tag, event, id, received, size, path);
        }
      });
  files_->set_session_id(session->public_id);
  // Target-side port forwarding. The capability switch is read per open, so
  // turning it off stops new forwards without dropping the session.
  forward_host_ = std::make_unique<port_forward_host>(
      std::make_shared<session_forward_link>(transport, options_.post),
      options_.port_forward_enabled);
  // The write policy is read live so flipping the settings switch takes
  // effect for the next offer without restarting the host.
  files_->set_write_policy([weak]() {
    file_transfer::write_policy policy;
    if (auto self = weak.lock()) {
      if (self->options_.auth) {
        const app_settings settings = self->options_.auth->settings();
        policy.enabled = settings.file_sandbox;
        if (!settings.file_sandbox_roots.empty()) {
          policy.roots.push_back(settings.file_sandbox_roots);
        }
      }
    }
    return policy;
  });
  // A viewer that sends no `dest` receives the host's layout:
  // <download_root>/<remote device id>/<YYYY-MM-DD>. The provider is read per
  // offer, so changing the root applies to the next transfer while one in
  // flight keeps the folder resolved when it was accepted.
  files_->set_default_destination([weak]() {
    std::string root;
    std::string remote_id;
    if (auto self = weak.lock()) {
      if (self->options_.auth) {
        root = effective_download_root(self->options_.auth->settings());
      }
      if (auto session = self->session_.lock()) {
        remote_id = !session->client_id.empty() ? session->client_id
                                                : session->peer_ip;
      }
    }
    if (root.empty()) root = default_download_root();
    if (root.empty()) return std::string();
    if (remote_id.empty()) remote_id = "unknown";
    return download_directory(root, remote_id, local_date_string());
  });
  transport->set_handlers(
      [weak](const std::string& text) {
        if (auto self = weak.lock()) self->on_text(text);
      },
      [weak](const uint8_t* data, std::size_t len) {
        if (auto self = weak.lock()) self->on_binary(data, len);
      },
      [weak](int code, const std::string& reason) {
        if (auto self = weak.lock()) self->on_close(code, reason);
      });
  // The terminal channel shares this socket with the picture. Registration
  // happens before the hello so a viewer that opens a terminal immediately
  // after authenticating already has a listener; the host-global ring keeps
  // the bytes either way.
  start_terminal_channel();

  if (initial_token != nullptr) {
    // The idle lock guards the *web page*, not remote access itself. Only a
    // browser reaches this path (`/ws/session?token=...`); a moLink client
    // connects with start(nullptr) and authenticates on its hello. A browser
    // tab left unattended must ask for the verification code again, but that
    // code has to be *able* to clear the lock — verifying first and then
    // asking hello_credential_may_unlock is what keeps a forgotten code from
    // becoming an unrecoverable state.
    const bool locked = hello_needs_unlock(options_.lock.get(), peer_ip);
    bool token_ok = false;
    bool session_token = false;
    bool totp_pending = false;
    if (options_.auth) {
      // With two-factor on, a bare code in the query string cannot carry the
      // second factor. Verify the first one without consuming it and let the
      // hello message (which has a `totp` field) finish the login.
      const bool totp_on = options_.auth->totp_required();
      const login_result result = options_.auth->login(
          *initial_token, std::string(), /*consume=*/!totp_on);
      if (result.ok) {
        session_token = result.session_token;
        // A verification code unlocks an idle-locked host; a session token
        // kept from before the lock does not (see session_auth.h). The lock
        // has to be checked *after* login, not used to skip it: skipping the
        // login while locked left only the web UI able to clear the lock, so
        // a viewer reconnecting through the directory was answered
        // `host_locked` forever even with the correct code.
        token_ok = hello_credential_may_unlock(locked, session_token);
      } else if (result.totp_required) {
        totp_pending = true;
      }
    }
    if (token_ok) {
      diag().log(diag_level::info, "session.auth", "token accepted",
                 {{"peer", peer_ip},
                  {"method", session_token ? "session" : "token"},
                  {"ok", "1"}});
      if (!registry_->set_authenticated(session)) {
        diag().log(diag_level::warn, "session.reject",
                   "authenticated session limit reached",
                   {{"reason", "limit"},
                    {"scope", "authenticated"},
                    {"peer", peer_ip},
                    {"limit",
                     std::to_string(session_registry::kMaxAuthenticated)}});
        send_error(transport.get(), "session_limit",
                   "the host has reached its authenticated session limit");
        close_transport(transport_close::policy, "session limit");
        return false;
      }
      if (session_token) {
        resume_token_ = *initial_token;
      } else {
        issue_resume_token();
      }
      // The verification code just cleared the idle lock for this peer. Done
      // after the session was registered so a rejected registration does not
      // unlock the host without a session to show for it.
      if (locked && options_.lock) options_.lock->unlock();
      if (options_.lock) options_.lock->record_success(peer_ip);
    } else if (!locked && totp_pending) {
      // Keep the connection alive until the hello carries the six-digit code.
      // This is not a failed attempt: the first factor was correct.
    } else {
      // A valid session token that merely may not unlock is not a failed
      // attempt: the peer proved it holds a real credential. Charging it to
      // the per-address budget would let a page reconnect itself into a ban
      // while the host sits locked.
      if (!(locked && session_token)) {
        diag().log(diag_level::warn, "session.auth", "token rejected",
                   {{"peer", peer_ip}, {"method", "token"}, {"ok", "0"}});
        if (options_.lock) {
          const int delay = options_.lock->record_failure(peer_ip);
          if (delay != 0) {
            const bool banned = delay < 0;
            send_error(transport.get(),
                       banned ? "ip_banned" : "too_many_attempts",
                       banned ? "this address is blocked"
                              : "too many failed attempts; wait before trying again");
            close_transport(transport_close::policy,
                             banned ? "ip banned" : "too many attempts");
            return false;
          }
        }
      }
      send_error(transport.get(), "host_locked",
                 "the host is locked; enter the verification code to unlock it");
      close_transport(transport_close::policy, "host locked");
      return false;
    }
  }

  if (session->authenticated && options_.capture) {
    options_.capture->set_active(true);
    // Start the new session on the stream: the first full-screen tile
    // keyframe is the expensive one, and paying it made the first seconds
    // stutter. Ten seconds later the movement rule decides again.
    options_.capture->request_stream(10000);
  }
  if (session->authenticated) {
    send_welcome_message();
  } else {
    // Do not name the lock here. At this point the peer has not said what it
    // is, so a `host_locked` would turn away native viewers (desktop shell,
    // Android, the directory relay) that are not the web page the lock is
    // about — that left them permanently locked out with no way back. Asking
    // for a hello costs one round trip and lets the hello answer with the
    // right error for the client it turns out to be: `host_locked` for a
    // stale browser tab, a normal login for everything else.
    uvcpp_json j;
    j["type"] = "hello_required";
    j["protocol"] = protocol::kProtocolVersion;
    // The window, stated before the viewer sends credentials. A page that
    // cannot be served can stop here instead of spending a login attempt on a
    // hello the host would refuse anyway.
    j["protocol_min"] = protocol::kProtocolMin;
    j["protocol_max"] = protocol::kProtocolMax;
    j["service"] = MOLINK_CORE_SERVICE;
    j["version"] = options_.version;
    send_json(transport.get(), j);
  }
  start_held_key_scan();
  return true;
}

void session_controller::send_welcome_message() {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  if (transport && session) {
    send_welcome(transport.get(), *session, options_, resume_token_);
    if (!announced_initial_files_) {
      announced_initial_files_ = true;
      announce_current_clipboard("connect");
    }
    attach_chat();
    attach_call();
  }
}

/// Push the host's current clipboard to this one session.
///
/// Called once after authentication (`reason=connect`) and whenever the viewer
/// names this session as the visible tab (`reason=switch`). Both formats are
/// announced from the same snapshot; the files travel as zero-byte virtual
/// descriptors, so selecting a tab never uploads anything by itself. A
/// duplicate value is still delivered: the point of a switch is that this
/// viewer did not necessarily see the value the previous active one did.
void session_controller::announce_current_clipboard(const char* reason) {
  if (!options_.clipboard || !options_.clipboard->available()) return;
  const std::shared_ptr<session_info> session = session_.lock();
  if (!session || !session->authenticated || session->transport.expired()) return;
  if (!protocol::channel_enabled(session->channels,
                                 protocol::session_channel::clipboard)) {
    // The viewer declared a channel set without clipboard. The routing path
    // already excludes it; this keeps the per-connect snapshot from reading
    // the host clipboard for nobody.
    return;
  }
  const uint32_t session_id = session->id;
  const std::string reason_text = reason != nullptr ? reason : "connect";
  std::shared_ptr<session_registry> registry = registry_;
  auto post = options_.post;
  std::shared_ptr<clipboard_service> clipboard = options_.clipboard;
  const std::string device = options_.device_id;

  clipboard->request_rich_text([registry, post, device, session_id,
                                reason_text](clipboard_rich_text value) {
    std::string text = std::move(value.text);
    std::string html = std::move(value.html);
    if (text.empty() || text.size() > 192 * 1024) return;
    if (html.size() > kMaxClipboardHtmlBytes) html.clear();
    const std::string hash = clipboard_hash(text);
    const std::string key = clipboard_text_key(hash, text.size());
    // The periodic poll must not re-announce what the switch just sent.
    clipboard_note_last_text(key);
    auto deliver = [registry, session_id, text = std::move(text),
                    html = std::move(html), hash, key, device, reason_text] {
      const std::shared_ptr<session_info> live = registry->find(session_id);
      if (!live || !live->authenticated) return;
      std::shared_ptr<session_transport> transport = live->transport.lock();
      if (!transport) return;
      g_clipboard_echoes.remember(session_id, key,
                                  clipboard_echo_direction::delivered,
                                  now_ms());
      uvcpp_json out;
      out["type"] = "clipboard-sync";
      out["text"] = text;
      out["hash"] = hash;
      out["chain"] = device;
      // Same pair the `clipboard get` reply carries: the viewer writes both
      // formats to its own clipboard so a paste into a word processor keeps
      // the formatting. Old viewers ignore the field.
      if (!html.empty()) out["html"] = html;
      send_json(transport.get(), out);
      diag().log(diag_level::info, "clipboard.announce", std::string(),
                 {{"target", std::to_string(session_id)},
                  {"direction", reason_text},
                  {"kind", "text"},
                  {"bytes", std::to_string(text.size())},
                  {"html_bytes", std::to_string(html.size())}});
    };
    if (post) {
      post(std::move(deliver));
    } else {
      deliver();
    }
  });

  clipboard->request_files([registry, post, clipboard, session_id,
                            reason_text](std::vector<clipboard_file> files) {
    files.erase(std::remove_if(files.begin(), files.end(),
                               [](const clipboard_file& file) {
                                 return !clipboard_file_is_announceable(file);
                               }),
                files.end());
    if (files.empty()) return;
    // This session gets the list directly; the periodic poll must not send it
    // again a moment later. The generation names the copy, so a later copy of
    // the same paths still travels.
    const std::string signature = clipboard_files_signature(files);
    clipboard_take_files_signature(
        signature, clipboard ? clipboard->content_generation() : 0);
    const bool nested = clipboard && clipboard->nested_rdp();
    const std::string key = clipboard_files_key(signature);
    auto deliver = [registry, session_id, files = std::move(files), nested,
                    key, reason_text] {
      const std::shared_ptr<session_info> live = registry->find(session_id);
      if (!live || !live->authenticated || live->transport.expired()) return;
      g_clipboard_echoes.remember(session_id, key,
                                  clipboard_echo_direction::delivered,
                                  now_ms());
      send_clipboard_files_to(registry, *live, files, nested);
      diag().log(diag_level::info, "clipboard.announce", std::string(),
                 {{"target", std::to_string(session_id)},
                  {"direction", reason_text},
                  {"kind", "files"},
                  {"files", std::to_string(files.size())}});
    };
    if (post) {
      post(std::move(deliver));
    } else {
      deliver();
    }
  });
}

void session_controller::issue_resume_token() {
  if (!resume_token_.empty()) return;
  if (options_.auth) resume_token_ = options_.auth->create_session();
}

void session_controller::attach_call() {
  if (!options_.call || call_subscription_ != 0) return;
  std::weak_ptr<session_controller> weak = weak_from_this();
  call_subscription_ = options_.call->subscribe(
      [weak](const call_snapshot& snapshot, const std::string& event) {
        if (auto self = weak.lock()) self->on_call_event(snapshot, event);
      });
}

void session_controller::on_call_event(const call_snapshot& snapshot,
                                       const std::string& event) {
  // The host accepts/declines through /api/call, so this runs on an HTTP
  // worker thread. The voice engine, its WASAPI objects and the websocket
  // belong to the app loop; marshal before touching any of them.
  const std::weak_ptr<session_controller> weak = weak_from_this();
  auto deliver = [weak, snapshot, event] {
    if (auto self = weak.lock()) self->apply_call_event(snapshot, event);
  };
  if (options_.post) {
    options_.post(std::move(deliver));
  } else {
    deliver();
  }
}

void session_controller::apply_call_event(const call_snapshot& snapshot,
                                          const std::string& event) {
  std::shared_ptr<session_info> session = session_.lock();
  if (!session) return;
  // hangup()/decline()/end() clear the snapshot's session id before they
  // notify, so an owner check would swallow the event: the host microphone
  // would keep running after the caller hung up, and other viewers would
  // never learn the call ended. These two events go to every session.
  const bool global_event = event == "ended" || event == "declined";
  if (!global_event && snapshot.session_id != session->id) return;
  uvcpp_json j;
  j["type"] = "call";
  j["action"] = event;
  j["host_microphone"] = snapshot.host_microphone;
  j["started_ms"] = snapshot.started_ms;
  send_json_string(uvcpp_json_dump(j));
  if (event == "accepted") {
    start_voice();
  } else if (event == "ended" || event == "declined") {
    stop_voice();
  }
}

void session_controller::start_voice() {
  if (voice_active_ || !options_.voice) return;
  std::weak_ptr<session_controller> weak = weak_from_this();
  auto post = options_.post;
  std::string error;
  voice_active_ = options_.voice->start(
      [weak, post](std::vector<uint8_t> pcm) {
        auto deliver = [weak, pcm = std::move(pcm)]() mutable {
          if (auto self = weak.lock()) self->send_voice(std::move(pcm));
        };
        if (post) {
          post(std::move(deliver));
        } else {
          deliver();
        }
      },
      error);
  if (!voice_active_) {
    uvcpp_json j;
    j["type"] = "call";
    j["action"] = "audio_error";
    j["message"] = error;
    send_json_string(uvcpp_json_dump(j));
  }
}

void session_controller::stop_voice() {
  if (!voice_active_) return;
  if (options_.voice) options_.voice->stop();
  voice_active_ = false;
}

void session_controller::send_voice(std::vector<uint8_t> pcm) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open() || pcm.empty()) return;
  std::vector<uint8_t> out;
  std::string error;
  if (protocol::encode_packet_into(
          out, static_cast<uint8_t>(protocol::packet_type::voice), 0, 0, 0,
          epoch_us(), pcm.data(), pcm.size(), error)) {
    if (send_realtime_audio(session_, out)) return;
    transport->send_binary(transport_channel::audio, out.data(), out.size());
  }
}

void session_controller::start_rtc(const std::shared_ptr<session_info>& session) {
#if MOLINK_HAVE_WEBRTC
  if (!session || session->rtc) return;
  // No H.264 stream encoder means no pictures on this track. The welcome
  // already said `webrtc=false`; refusing here keeps an old page that ignores
  // that field from building a peer that stays black.
  if (!host_can_encode_h264_stream()) return;
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport) return;

  rtc_session::config config;
  // Field setup: MOLINK_STUN_HOST is the same variable the native P2P path
  // uses, so one environment configures both. TURN is opt-in.
  if (const char* stun = std::getenv("MOLINK_STUN_HOST");
      stun != nullptr && *stun != '\0') {
    config.ice_servers.push_back(std::string("stun:") + stun + ":3478");
  }
  if (const char* turn = std::getenv("MOLINK_TURN_URL");
      turn != nullptr && *turn != '\0') {
    config.ice_servers.push_back(turn);
  }

  auto rtc = std::make_shared<rtc_session>();
  session->rtc = rtc;
  const uint32_t id = session->id;
  auto registry_ref = registry_;
  auto post = options_.post;
  std::weak_ptr<session_controller> weak = weak_from_this();

  rtc_session::callbacks cb;
  cb.on_local_description = [post, registry_ref, id](const std::string& type,
                                                     const std::string& sdp) {
    post_rtc_signal(post, registry_ref, id, type.c_str(), sdp, "", "");
  };
  cb.on_local_candidate = [post, registry_ref, id](
                              const std::string& candidate,
                              const std::string& mid) {
    post_rtc_signal(post, registry_ref, id, "ice", "", candidate, mid);
  };
  cb.on_state = [post, registry_ref, id](const char* state) {
    if (std::getenv("MOLINK_RTC_LOG") != nullptr) {
      std::fprintf(stderr, "webrtc[%u]: %s\n", id, state);
    }
    // A failed or closed peer keeps ICE sockets and a DTLS context alive
    // forever otherwise; the session falls back to the MOLK path.
    const std::string name(state);
    if (name != "failed" && name != "closed") return;
    if (!post) return;
    post([registry_ref, id] {
      if (auto session = registry_ref->find(id)) {
        if (session->rtc) {
          session->rtc->close();
          session->rtc.reset();
        }
      }
    });
  };
  // A live video track is a decoder: from now on this session can take the
  // H.264 stream even if it never advertised WebCodecs support.
  cb.on_data_channel_open = [post, registry_ref, id] {
    if (!post) return;
    post([registry_ref, id] {
      if (auto session = registry_ref->find(id)) session->h264_stream = true;
    });
  };
  cb.on_text = [weak, id](const std::string& text) {
    if (auto self = weak.lock()) {
      if (auto post = self->options_.post) {
        post([weak, id, text] {
          if (auto controller = weak.lock()) controller->on_text(text);
        });
      }
    }
  };
  cb.on_keyframe_request = [weak] {
    if (auto self = weak.lock()) {
      if (self->options_.capture) self->options_.capture->request_keyframe();
    }
  };
  cb.on_binary = [weak](const std::vector<uint8_t>& data) {
    if (auto self = weak.lock()) {
      if (auto post = self->options_.post) {
        post([weak, data] {
          if (auto controller = weak.lock()) {
            controller->on_binary(data.data(), data.size());
          }
        });
      }
    }
  };

  std::string error;
  if (!rtc->start(config, std::move(cb), &error)) {
    std::fprintf(stderr, "webrtc[%u]: %s\n", id, error.c_str());
    session->rtc.reset();
  }
#else
  (void)session;
#endif
}

void session_controller::send_json_string(const std::string& text) {
  std::shared_ptr<session_transport> transport = transport_;
  if (transport && transport->is_open()) {
    transport->send_text(transport_channel::control, text);
  }
}

bool session_controller::terminal_channel_open() const {
  if (!options_.terminal || !options_.terminal_enabled) return false;
  return options_.terminal_enabled();
}

void session_controller::start_terminal_channel() {
  if (!options_.terminal || terminal_viewer_ != 0) return;
  terminal_viewer_ = options_.terminal->register_viewer();
  std::weak_ptr<session_controller> weak = weak_from_this();
  terminal_listener_ = options_.terminal->add_listener(
      [weak](uint64_t id, uint64_t seq, const uint8_t* data,
             std::size_t len) {
        if (auto self = weak.lock()) {
          self->send_terminal_output(id, seq, data, len);
        }
      },
      [weak](uint64_t id, int code) {
        auto self = weak.lock();
        if (!self || self->terminal_attached_.erase(id) == 0) return;
        uvcpp_json j;
        j["type"] = "term-exit";
        j["id"] = id;
        j["code"] = code;
        self->send_terminal_json(j);
      });
}

void session_controller::stop_terminal_channel() {
  if (options_.terminal) {
    if (terminal_listener_ != 0) {
      options_.terminal->remove_listener(terminal_listener_);
      terminal_listener_ = 0;
    }
    if (terminal_viewer_ != 0) {
      // Reclaims the terminals this connection opened; another viewer's
      // terminals are only detached and keep running.
      options_.terminal->release_viewer(terminal_viewer_);
      terminal_viewer_ = 0;
    }
  }
  terminal_attached_.clear();
}

void session_controller::send_terminal_json(const uvcpp_json& j) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open()) return;
  const std::string body = uvcpp_json_dump(j);
  transport->send_text(transport_channel::control, body);
}

void session_controller::send_terminal_output(uint64_t id, uint64_t seq,
                                              const uint8_t* data,
                                              std::size_t len) {
  if (len == 0 || data == nullptr) return;
  if (terminal_attached_.count(id) == 0) return;
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open()) return;
  const std::shared_ptr<session_info> session = session_.lock();
  const uint32_t session_id = session ? session->id : 0;
  std::size_t offset = 0;
  while (offset < len) {
    // Parenthesised: windows.h defines min()/max() as macros.
    const std::size_t chunk =
        (std::min)(protocol::kTerminalChunkBytes, len - offset);
    const std::vector<uint8_t> body = protocol::encode_terminal_output(
        id, seq + offset, data + offset, chunk);
    std::vector<uint8_t> out;
    std::string err;
    if (!protocol::encode_packet_into(
            out, static_cast<uint8_t>(protocol::packet_type::terminal_data),
            0, session_id, 0, epoch_us(), body.data(), body.size(), err)) {
      return;
    }
    // Terminal bytes are a reliable stream, not a picture: they ride the
    // control channel, which is ordered and never drops a frame for being
    // stale. The ring buffer still covers a slow viewer: `term-attach` with
    // the last rendered sequence number replays whatever the socket missed.
    transport->send_binary(transport_channel::control, out.data(), out.size());
    offset += chunk;
  }
}

void session_controller::on_terminal_text(const std::string& type,
                                          const uvcpp_json& j) {
  std::shared_ptr<session_transport> transport = transport_;
  const std::shared_ptr<session_info> session = session_.lock();
  if (!transport || !session || !options_.terminal) return;

  const std::string peer_ip = transport->peer_ip();
  // Same error shape as `/ws/terminal`: `id` names the tab the error belongs
  // to, so the page can flag that tab instead of showing a detached message.
  const auto fail = [this, &peer_ip](const char* code,
                                     const std::string& message,
                                     uint64_t id) {
    uvcpp_json j;
    j["type"] = "error";
    j["code"] = code;
    if (!message.empty()) j["message"] = message;
    if (id != 0) j["id"] = id;
    send_terminal_json(j);
    std::vector<diag_field> fields;
    fields.push_back({"peer", peer_ip});
    fields.push_back({"err_code", code});
    if (id != 0) fields.push_back({"id", std::to_string(id)});
    diag().log(diag_level::warn, "term.channel.error", message, fields);
  };

  if (!terminal_channel_open()) {
    fail("terminal_disabled", "the host has not enabled the remote terminal", 0);
    return;
  }
  if (!protocol::channel_enabled(session->channels,
                                 protocol::session_channel::terminal)) {
    // Declaring a channel set without `terminal` is a deliberate opt-out; the
    // request is refused by name rather than silently ignored.
    fail("channel_off", "this session did not negotiate the terminal channel", 0);
    return;
  }
  if (terminal_viewer_ == 0) {
    fail("terminal_unavailable", "the terminal service is not attached", 0);
    return;
  }

  const auto read_id = [&j]() -> uint64_t {
    const auto it = j.find("id");
    if (it == j.end() || !it->is_number()) return 0;
    const double value = it->get<double>();
    if (!(value >= 1.0) || value > 9007199254740991.0) return 0;
    return static_cast<uint64_t>(value);
  };
  const auto read_dimension = [&j](const char* key, int fallback) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number()) return fallback;
    const double value = it->get<double>();
    if (!(value > 0.0)) return fallback;
    if (value > 1000.0) return 1000;
    return static_cast<int>(value);
  };

  if (type == "term-open") {
    const int cols = read_dimension("cols", 80);
    const int rows = read_dimension("rows", 24);
    const std::string shell = string_field(j, "shell");
    if (shell.size() > 4096) {
      fail("bad_terminal_request", "shell command is too long", 0);
      return;
    }
    std::string err;
    const uint64_t id =
        options_.terminal->open(terminal_viewer_, shell, cols, rows, err);
    if (id == 0) {
      // Same distinction as `/ws/terminal`: a host without a PTY backend is
      // `terminal_unavailable`, not a retryable open failure.
      const bool unavailable =
          err.rfind("terminal_unavailable", 0) == 0 || !pty_supported();
      fail(unavailable ? "terminal_unavailable" : "terminal_open_failed", err,
           0);
      return;
    }
    terminal_attached_.insert(id);
    uvcpp_json reply;
    reply["type"] = "term-opened";
    reply["id"] = id;
    send_terminal_json(reply);
    diag().log(diag_level::info, "term.channel.open", "terminal opened",
               {{"peer", peer_ip},
                {"id", std::to_string(id)},
                {"cols", std::to_string(cols)},
                {"rows", std::to_string(rows)}});
    return;
  }

  const uint64_t id = read_id();
  if (id == 0) {
    fail("bad_terminal_request", "a positive id is required", 0);
    return;
  }

  if (type == "term-attach") {
    uint64_t from_seq = 0;
    if (const auto it = j.find("seq"); it != j.end() && it->is_number()) {
      const double value = it->get<double>();
      if (value > 0.0) {
        from_seq = static_cast<uint64_t>(
            (std::min)(value, 9007199254740991.0));
      }
    }
    std::vector<uint8_t> replay;
    uint64_t replay_seq = 0;
    bool truncated = false;
    std::string err;
    if (!options_.terminal->attach(terminal_viewer_, id, from_seq, replay,
                                   replay_seq, truncated, err)) {
      fail(err == "terminal not found" ? "term_not_found" : "term_limit", err,
           id);
      return;
    }
    terminal_attached_.insert(id);
    // Receipt first: `seq` is the first replayed byte and `truncated` says the
    // requested offset was already evicted from the 1 MiB ring, so the page
    // can show the gap notice before the replay frames arrive.
    uvcpp_json receipt;
    receipt["type"] = "term-attached";
    receipt["id"] = id;
    receipt["seq"] = replay_seq;
    receipt["truncated"] = truncated;
    send_terminal_json(receipt);
    send_terminal_output(id, replay_seq, replay.data(), replay.size());
    int code = 0;
    if (options_.terminal->exit_code(id, code)) {
      terminal_attached_.erase(id);
      uvcpp_json exit;
      exit["type"] = "term-exit";
      exit["id"] = id;
      exit["code"] = code;
      send_terminal_json(exit);
    }
    return;
  }

  if (type == "term-resize") {
    const int cols = read_dimension("cols", 80);
    const int rows = read_dimension("rows", 24);
    if (terminal_attached_.count(id) == 0 ||
        !options_.terminal->resize(id, cols, rows)) {
      fail("term_not_found", "terminal is not open", id);
    }
    return;
  }

  // term-close
  if (terminal_attached_.erase(id) == 0) {
    fail("term_not_found", "terminal is not open", id);
    return;
  }
  options_.terminal->close(id, "viewer");
}

bool session_controller::send_file_chunk(uint32_t id, uint64_t offset,
                                         const uint8_t* data,
                                         std::size_t len) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open()) return false;
  std::vector<uint8_t> payload(16 + len);
  std::memcpy(payload.data(), &id, sizeof(id));
  std::memset(payload.data() + 4, 0, 4);
  std::memcpy(payload.data() + 8, &offset, sizeof(offset));
  if (len != 0) std::memcpy(payload.data() + 16, data, len);
  std::vector<uint8_t> out;
  std::string err;
  if (protocol::encode_packet_into(
          out, static_cast<uint8_t>(protocol::packet_type::file_data), 0, 0, 0,
          epoch_us(), payload.data(), payload.size(), err)) {
    if (send_realtime_file(session_, out)) return true;
    return transport->send_binary(transport_channel::file, out.data(), out.size());
  }
  return false;
}

void session_controller::send_clipboard_file_reply(uint32_t id,
                                                   uint32_t status,
                                                   uint64_t offset,
                                                   const uint8_t* data,
                                                   std::size_t len) {
  try {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open()) return;
  std::vector<uint8_t> payload(16 + len);
  auto put_u32 = [&payload](std::size_t at, uint32_t value) {
    payload[at] = static_cast<uint8_t>(value & 0xff);
    payload[at + 1] = static_cast<uint8_t>((value >> 8) & 0xff);
    payload[at + 2] = static_cast<uint8_t>((value >> 16) & 0xff);
    payload[at + 3] = static_cast<uint8_t>((value >> 24) & 0xff);
  };
  put_u32(0, id);
  put_u32(4, status);
  for (int i = 0; i < 8; ++i) {
    payload[8 + static_cast<std::size_t>(i)] =
        static_cast<uint8_t>((offset >> (8 * i)) & 0xff);
  }
  if (len != 0 && data != nullptr) {
    std::memcpy(payload.data() + 16, data, len);
  }
  std::vector<uint8_t> out;
  std::string err;
  if (!protocol::encode_packet_into(
          out, static_cast<uint8_t>(protocol::packet_type::clipboard_file), 0,
          0, 0, epoch_us(), payload.data(), payload.size(), err)) {
    return;
  }
  // File content, so it rides the file channel: a 256 KiB reply must not
  // head-of-line block input and control messages. When a WebRTC data channel
  // is up it has its own "file" channel; use it like an ordinary transfer.
  if (send_realtime_file(session_, out)) return;
  transport->send_binary(transport_channel::file, out.data(), out.size());
  } catch (const std::exception& error) {
    diag().log(diag_level::error, "clipboard.pull.error", error.what(),
               {{"id", std::to_string(id)}, {"where", "reply"}});
  } catch (...) {
    diag().log(diag_level::error, "clipboard.pull.error", "unknown exception",
               {{"id", std::to_string(id)}, {"where", "reply"}});
  }
}

void session_controller::send_audio(audio_pcm_ptr pcm, bool resume) {
  if (!pcm || pcm->empty()) return;
  send_audio_payload(reinterpret_cast<const uint8_t*>(pcm->data()),
                     pcm->size() * sizeof(int16_t), "pcm", resume);
}

void session_controller::send_audio_opus(audio_opus_packet packet, bool resume) {
  if (!packet || packet->empty()) return;
  send_audio_payload(packet->data(), packet->size(), "opus", resume);
}

void session_controller::send_audio_payload(const uint8_t* bytes,
                                            std::size_t size, const char* codec,
                                            bool resume) {
  std::shared_ptr<session_transport> transport = transport_;
  if (!transport || !transport->is_open() || bytes == nullptr || size == 0) {
    return;
  }
  if (resume) {
    // Announce the new format before the first packet. The same packet also
    // carries the resume flag, so a WebRTC audio channel (which is unordered
    // relative to this control message) still resets the viewer's buffer.
    const audio_format format =
        options_.audio ? options_.audio->format() : audio_format{};
    uvcpp_json marker;
    marker["type"] = "audio";
    marker["action"] = "resume";
    marker["rate"] = format.sample_rate;
    marker["channels"] = format.channels;
    // The codec can differ from the welcome when a viewer negotiated Opus and
    // the hub later lost the library; naming it per stretch keeps a decoder
    // from reading a PCM packet as Opus.
    marker["codec"] = codec;
    // The quality profile this stretch was encoded at. A viewer showing the
    // profile in its audio tooltip updates from here when the host switches
    // it live; the field is additive, so older viewers ignore it.
    if (options_.audio) marker["quality"] = options_.audio->quality();
    send_json(transport.get(), marker);
  }
  const uint16_t flags = resume ? protocol::kPacketFlagAudioResume : 0;
  std::vector<uint8_t> out;
  std::string err;
  if (protocol::encode_packet_into(
          out, static_cast<uint8_t>(protocol::packet_type::audio), flags, 0, 0,
          epoch_us(), bytes, size, err)) {
    if (!send_realtime_audio(session_, out)) {
      transport->send_binary(transport_channel::audio, out.data(), out.size());
    }
    // Count what left the host, whichever carrier took it. The stats panel
    // reads these counters, so a channel that negotiated but never carried
    // sound is visible without a packet capture. The same bytes also feed a
    // closed rate window: the loopback gates silence, so the lifetime total
    // alone cannot say whether the channel is quiet *now* or was never used.
    if (const std::shared_ptr<session_info> session = session_.lock()) {
      ++session->audio_packets;
      session->audio_bytes += out.size();
      if (session->audio_rate) {
        note_byte_rate(*session->audio_rate, out.size(), now_ms());
      }
    }
  }
}

void session_controller::attach_chat() {
  const std::shared_ptr<session_info> session = session_.lock();
  if (session &&
      !protocol::channel_enabled(session->channels,
                                 protocol::session_channel::chat)) {
    // A page that declared its channels without `chat` does not subscribe:
    // otherwise every chat message on the host would still be pushed to it.
    return;
  }
  if (!options_.chat || chat_subscription_ != 0) return;
  chat_history();
  std::weak_ptr<session_transport> transport = transport_;
  auto post = options_.post;
  chat_subscription_ = options_.chat->subscribe(
      [transport, post](const chat_message& message) {
        uvcpp_json item;
        item["type"] = "chat";
        item["action"] = "message";
        item["id"] = message.id;
        item["from"] = message.from;
        item["sender_name"] = message.sender_name;
        item["sender_id"] = message.sender_id;
        item["sender_session"] = message.sender_session;
        item["text"] = message.text;
        item["ts"] = message.ts_ms;
        const std::string body = uvcpp_json_dump(item);
        auto deliver = [transport, body] {
          if (auto open = transport.lock(); open && open->is_open()) {
            open->send_text(transport_channel::control, body);
          }
        };
        if (post) {
          post(std::move(deliver));
        } else {
          deliver();
        }
      });
}

void session_controller::chat_history() {
  if (!options_.chat) return;
  const std::vector<chat_message> history = options_.chat->history(0);
  uvcpp_json j;
  j["type"] = "chat";
  j["action"] = "history";
  uvcpp_json messages = uvcpp_json::array();
  for (const chat_message& message : history) {
    uvcpp_json item;
    item["id"] = message.id;
    item["from"] = message.from;
    item["sender_name"] = message.sender_name;
    item["sender_id"] = message.sender_id;
    item["sender_session"] = message.sender_session;
    item["text"] = message.text;
    item["ts"] = message.ts_ms;
    messages.push_back(std::move(item));
  }
  j["messages"] = std::move(messages);
  send_json_string(uvcpp_json_dump(j));
}

void session_controller::approve_access_request(const std::string& policy) {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  if (!transport || !session) return;
  session->access_request_id = 0;
  registry_->set_awaiting_approval(session, false);
  if (!registry_->set_authenticated(session)) {
    diag().log(diag_level::warn, "session.reject",
               "authenticated session limit reached",
               {{"reason", "limit"},
                {"scope", "authenticated"},
                {"peer", session->peer_ip},
                {"limit", std::to_string(session_registry::kMaxAuthenticated)}});
    send_error(transport.get(), "session_limit",
               "the host has reached its authenticated session limit");
    close_transport(transport_close::policy, "session limit");
    return;
  }
  // The local user can narrow this one connection while approving it. An
  // empty policy keeps the host-wide default chosen in Security settings.
  if (!policy.empty() && valid_access_policy(policy)) {
    registry_->set_capabilities(session->id, capabilities_for_policy(policy));
  }
  if (!intent_wants_video(session->intent)) {
    registry_->set_capabilities(
        session->id,
        session_intent_capabilities(registry_->capabilities(session->id),
                                    session->intent));
  }
  registry_->touch(*session);
  issue_resume_token();
  diag().log(diag_level::info, "session.open", std::string(),
             {{"peer", session->peer_ip},
              {"intent", session_intent_name(session->intent)},
              {"session_id", session->public_id},
              {"approved", "1"}});
  if (options_.capture && intent_wants_video(session->intent)) {
    options_.capture->set_active(true);
    options_.capture->request_stream(10000);
  }
  send_welcome_message();
}

void session_controller::deny_access_request() {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  if (!transport || !session) return;
  session->access_request_id = 0;
  registry_->set_awaiting_approval(session, false);
  send_error(transport.get(), "access_denied",
             "the host declined the request");
  close_transport(transport_close::policy, "access denied");
}

void session_controller::on_text(const std::string& text) {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  if (!transport || !session) return;
  const std::string peer_ip = transport->peer_ip();

  session->last_seen_ms = now_ms();
  if (options_.lock) options_.lock->touch(!is_loopback_peer(peer_ip));

  // A connection that has not authenticated yet has no business sending bulk
  // control documents. The transport allows 1 MiB for authenticated traffic;
  // the pending stage is capped much lower so 64 waiting connections cannot
  // buffer a megabyte each.
  constexpr std::size_t kUnauthenticatedMessageBytes = 128u * 1024u;
  if (!session->authenticated &&
      text.size() > kUnauthenticatedMessageBytes) {
    diag().log(diag_level::warn, "session.reject",
               "unauthenticated message too large",
               {{"reason", "message_too_large"},
                {"peer", peer_ip},
                {"bytes", std::to_string(text.size())}});
    send_error(transport.get(), "message_too_large",
               "messages from an unauthenticated connection are limited to "
               "128 KiB");
    close_transport(transport_close::policy, "message too large");
    return;
  }

  uvcpp_json j;
  const uvcpp::json_status status = uvcpp::uvcpp_json_parse(text, j);
  if (status != uvcpp::json_status::OK || !j.is_object()) {
    send_error(transport.get(), "bad_json",
               "control message must be a JSON object");
    return;
  }
  const std::string type = string_field(j, "type");

  auto require_auth = [&]() -> bool {
    if (session->authenticated) return true;
    send_error(transport.get(), "unauthorized",
               "send a hello message with a valid token");
    return false;
  };

  /// A narrowed session must name the capability it lacks rather than have the
  /// host silently discard its message.
  auto require_cap = [&](capability value) -> bool {
    if (registry_->has_capability(session->id, value)) return true;
    send_forbidden(transport.get(), value);
    return false;
  };

  /// Messages that only exist on one channel are refused by name when the
  /// viewer did not declare that channel in hello. Without this, a hello list
  /// that missed a name looked like a dead panel: the message was accepted and
  /// then did nothing, so the cause never reached the log or the page. The
  /// files and terminal paths already answer this way; input, clipboard, chat
  /// and audio now do too.
  auto require_channel = [&](protocol::session_channel channel) -> bool {
    if (protocol::channel_enabled(session->channels, channel)) return true;
    std::string message =
        std::string("this session did not negotiate the ") +
        protocol::channel_name(channel) + " channel";
    if (channel == protocol::session_channel::clipboard &&
        options_.clipboard == nullptr) {
      // Not a negotiation miss: this host has nothing to carry. Saying "did
      // not negotiate" would send the viewer looking at its own hello.
      message =
          "the host has no clipboard backend (switched off or not started)";
    }
    send_error(transport.get(), "channel_off", message);
    diag().log(diag_level::warn, "session.channel.error", message,
               {{"peer", peer_ip},
                {"type", type},
                {"channel", protocol::channel_name(channel)}});
    return false;
  };

  /// Screen-scoped messages (frame pulls, presets, display switches, codec
  /// changes) are meaningless for a files/chat/terminal page. Refuse them
  /// explicitly instead of touching the host-wide encoder for a viewer that
  /// has no picture.
  auto require_video_intent = [&]() -> bool {
    if (intent_wants_video(session->intent)) return true;
    send_error(transport.get(), "intent_mismatch",
               "this session did not request the remote screen");
    return false;
  };

  if (type == "logs") {
    // Reading the host's diagnostics is a privileged operation: the tail can
    // name peers and paths, even though credentials and clipboard content are
    // stripped before they are ever written.
    if (!require_auth()) return;
    if (!require_cap(capability::logs)) return;
    const std::string action = string_field(j, "action");
    if (action == "tail") {
      int lines = 500;
      if (const auto it = j.find("lines");
          it != j.end() && it->is_number()) {
        lines = static_cast<int>(it->get<double>());
      }
      if (lines < 1) lines = 1;
      if (lines > 5000) lines = 5000;
      const std::string text = diag().tail(lines);
      uvcpp_json out;
      out["type"] = "logs";
      out["action"] = "tail";
      out["tail"] = text;
      out["size"] = static_cast<uint64_t>(text.size());
      out["lines"] = lines;
      send_json(transport.get(), out);
      return;
    }
    if (action == "info") {
      const diag_log::info info = diag().describe();
      uvcpp_json out;
      out["type"] = "logs";
      out["action"] = "info";
      out["enabled"] = info.enabled;
      out["directory"] = info.directory;
      out["retention_days"] = info.retention_days;
      out["current_bytes"] = info.current_bytes;
      out["file"] = info.current_file;
      send_json(transport.get(), out);
      return;
    }
    if (action == "enable" || action == "disable") {
      const bool on = action == "enable";
      if (!on) {
        // Record the switch itself before closing the file handle.
        diag().log(diag_level::info, "logs.state", "recording disabled",
                   {{"peer", peer_ip}});
      }
      if (options_.auth) options_.auth->set_diag_logs_enabled(on);
      diag().set_enabled(on);
      if (on) {
        diag().cleanup_old_files();
        diag().log(diag_level::info, "logs.state", "recording enabled",
                   {{"peer", peer_ip}});
      }
      uvcpp_json out;
      out["type"] = "logs";
      out["action"] = "state";
      out["enabled"] = on;
      send_json(transport.get(), out);
      return;
    }
    send_error(transport.get(), "bad_logs_action",
               "action must be tail, info, enable or disable");
    return;
  }

  if (type == "hello") {
    // Wire-version gate. The three fields are optional, so a client from
    // before them keeps working as version 1; a malformed value is ignored
    // like any other unknown field rather than failing an otherwise valid
    // hello. A viewer that can read more than one layout may state a window
    // (`protocol_min`/`protocol_max`) instead of a single version; the session
    // runs whenever the viewer's window and this host's overlap. A window with
    // no overlap is declined before any of its messages are decoded.
    protocol::hello_version_claim hello_claim;
    hello_claim.has_version = number_field(j, "protocol", hello_claim.version);
    hello_claim.has_min = number_field(j, "protocol_min", hello_claim.min);
    hello_claim.has_max = number_field(j, "protocol_max", hello_claim.max);
    const protocol::hello_version hello_version =
        protocol::negotiate_hello_claim(hello_claim);
    session->viewer_protocol = hello_version.claimed;
    if (!hello_version.compatible()) {
      const std::string claimed =
          hello_version.claimed > 0
              ? std::to_string(hello_version.claimed)
              : std::string("unreadable");
      // The fields only reach this block when the host must refuse, so any
      // stated bound is a usable whole number; print it as one instead of the
      // default six decimals.
      auto bound_text = [](double value) {
        return std::to_string(static_cast<int>(value));
      };
      diag().log(diag_level::warn, "session.hello", "protocol unsupported",
                 {{"peer", peer_ip},
                  {"viewer", claimed},
                  {"viewer_min", hello_claim.has_min
                                     ? bound_text(hello_claim.min)
                                     : std::string("")},
                  {"viewer_max", hello_claim.has_max
                                     ? bound_text(hello_claim.max)
                                     : std::string("")},
                  {"verdict", protocol::hello_version_verdict_name(
                                  hello_version.verdict)},
                  {"host", std::to_string(protocol::kProtocolVersion)},
                  {"host_min", std::to_string(protocol::kProtocolMin)},
                  {"host_max", std::to_string(protocol::kProtocolMax)}});
      const std::string viewer_window =
          hello_claim.window_stated()
              ? (hello_claim.has_min && hello_claim.has_max
                     ? "viewer accepts protocol " + bound_text(hello_claim.min) +
                           ".." + bound_text(hello_claim.max)
                     : hello_claim.has_min
                           ? "viewer accepts protocol " +
                                 bound_text(hello_claim.min) + " and newer"
                           : "viewer accepts protocol up to " +
                                 bound_text(hello_claim.max))
              : (hello_version.verdict ==
                         protocol::hello_version_verdict::too_old
                     ? "viewer speaks only up to protocol " + claimed
                     : "viewer asked for protocol " + claimed);
      const std::string direction =
          hello_version.verdict == protocol::hello_version_verdict::too_old
              ? " (too old)"
              : " (too new)";
      send_error(transport.get(), "protocol_unsupported",
                 "host speaks protocol " +
                     std::to_string(protocol::kProtocolMin) + ".." +
                     std::to_string(protocol::kProtocolMax) + ", " +
                     viewer_window + direction);
      close_transport(transport_close::policy, "protocol version");
      return;
    }
    // Optional client identity; the shared chat uses it to say who typed a
    // message when several people are connected.
    const std::string client_name = string_field(j, "name");
    const std::string client_id = string_field(j, "device_id");
    if (!client_name.empty()) session->client_name = client_name.substr(0, 64);
    if (!client_id.empty()) session->client_id = client_id.substr(0, 64);
    // What this viewer can decode. Re-read on every hello, not just the first:
    // the page probes its decoders asynchronously and re-sends the hello when
    // a probe finishes, and a session approved by the host user is already
    // authenticated before its first hello arrives. Returning early without
    // this left the session claiming only H.264 forever.
    // Purpose of this connection. Read before the capabilities so a non-
    // desktop page cannot accidentally re-enable the video path by repeating
    // a hello with the browser's default flags.
    session->intent = normalize_session_intent(string_field(j, "intent"));
    // Which channels this connection wants. Read before the capabilities, and
    // re-read on a repeat hello for the same reason they are: a page may resend
    // hello after its decoder probe settles.
    const protocol::channel_declaration hello_channels =
        read_hello_channels(j);
    const auto read_hello_capabilities = [&] {
      // One reader for the flat hello fields and the nested `capabilities`
      // object; see viewer_capabilities.h for the precedence rule.
      const viewer_capabilities caps = read_viewer_capabilities(j);
      session->channels = hello_channels.channels;
      // What was asked for, kept before the host gates below trim it: the
      // welcome reports both so a held-back channel is explained, not guessed.
      session->channels_requested = hello_channels.channels;
      // The terminal channel is part of the host vocabulary, but this host may
      // have the feature switched off (or the build may not serve it). The
      // welcome must then answer `false`, never advertise an open that will be
      // refused. Re-applied on a repeat hello, so toggling the setting off
      // takes effect for the next handshake instead of only the next process.
      if (!terminal_channel_open()) {
        session->channels &=
            ~protocol::channel_bit(protocol::session_channel::terminal);
      }
      session->channels_declared = hello_channels.declared;
      session->av1 = caps.av1;
      session->av1_stream = caps.av1_stream;
      session->seq_clock = caps.seq_clock;
      session->tile_deflate = caps.tile_deflate;
      // A host whose clipboard is switched off (`--no-clipboard`) or whose
      // backend never started cannot move clipboard traffic in either
      // direction. The welcome's state block already says so; the channel set
      // has to agree, or the page keeps a clipboard panel that answers
      // nothing. Clearing the bit also makes `channels_refused` name the
      // channel for a viewer that asked for it. Only the absence of a backend
      // is a session-long fact: a backend that reports `available()` false for
      // a moment stays granted, because it may come back mid-session.
      const bool clipboard_carried = options_.clipboard != nullptr;
      session->clipboard_stream = clipboard_carried && clipboard_stream_capable(j);
      session->clipboard_pull = clipboard_carried && caps.clipboard_pull;
      // The receipt is a second field on a message type every client already
      // parses, so it goes only to a viewer that said it understands the
      // action: an older client would take `applied` for a remote copy.
      session->clipboard_ack = clipboard_carried && caps.clipboard_ack;
      session->audio_opus = caps.audio_opus;
      if (!clipboard_carried) {
        session->channels &=
            ~protocol::channel_bit(protocol::session_channel::clipboard);
      }
      // `video_push` only says "the host may drive my frame clock". It does
      // not say the window is on screen: only an explicit `video-push on`
      // grants a foreground lease, so a client that advertises this in hello
      // and then minimises cannot keep receiving the clipboard.
      session->push_enabled = caps.video_push;
      session->h264_stream = caps.h264;
      session->vp9_stream = caps.vp9;
      session->vp8_stream = caps.vp8;
      session->webrtc = caps.webrtc;
      session->frame_ack = caps.frame_ack;
      if (!intent_wants_video(session->intent) ||
          !protocol::channels_want_video(session->channels)) {
        // A files/chat/terminal session never receives a picture, so it must
        // not vote in the "every viewer can decode X" tests either. A viewer
        // that declared its channel set without video is the same case even
        // when its intent still says desktop.
        session->av1 = false;
        session->av1_stream = false;
        session->h264_stream = false;
        session->vp9_stream = false;
        session->vp8_stream = false;
        session->tile_deflate = false;
        session->push_enabled = false;
        session->webrtc = false;
        session->frame_ack = false;
        // The channel set follows: this page asked for no picture, so the
        // welcome must not claim the video channel is on.
        session->channels &=
            ~protocol::channel_bit(protocol::session_channel::video);
      }
      return caps;
    };
    // A repeat hello must not cost another use of a multi-use code: the relay
    // proxy replays one when its first datagram races the session setup, and
    // a reconnect replays the whole handshake.
    if (session->authenticated) {
      read_hello_capabilities();
      if (!intent_wants_video(session->intent) ||
          !protocol::channels_want_video(session->channels)) {
        registry_->set_capabilities(
            session->id, session_intent_capabilities(
                             registry_->capabilities(session->id),
                             session->intent));
      }
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr,
                     "host: hello (repeat) av1_stream=%d h264=%d vp9=%d "
                     "vp8=%d\n",
                     session->av1_stream ? 1 : 0,
                     session->h264_stream ? 1 : 0,
                     session->vp9_stream ? 1 : 0,
                     session->vp8_stream ? 1 : 0);
      }
      send_welcome_message();
      return;
    }
    // A locked host still accepts a session that presents the verification
    // code: the lock asks for the code again, it is not a blanket refusal.
    // The lock exists for the *web page* — an unattended browser tab on some
    // other machine must re-enter the code. A moLink client (desktop shell,
    // Android) is a trusted viewer with its own credential and must never be
    // turned away by it, so the gate is keyed on the `client` the hello names.
    const bool web_client = string_field(j, "client") == "molink-web";
    const bool locked_for_peer =
        web_client && hello_needs_unlock(options_.lock.get(), peer_ip);
    // `session` is the reconnect credential from a previous welcome. It is a
    // session token, not a code: checking it through valid_session() keeps it
    // from bypassing the temporary code's usage budget.
    //
    // A session token does not unlock the host. The idle lock exists to make
    // an unattended page ask for the code again, and a token that any browser
    // kept from before the lock would defeat exactly that. The verification
    // code is the only credential that unlocks; it is the secret shown on the
    // host, so the person who is allowed to continue is the one holding it.
    const std::string resume = string_field(j, "session");
    bool authenticated = false;
    // The credential was an existing (valid) session token. Rejecting it is
    // not a failed code attempt, so it must not spend the per-address budget:
    // a page that reconnects while the host is locked would otherwise lock
    // itself out after five tries.
    bool presented_session_token = false;
    if (locked_for_peer && !resume.empty() && options_.auth &&
        options_.auth->valid_session(resume)) {
      presented_session_token = true;
    }
    if (!resume.empty() && options_.auth && !locked_for_peer &&
        options_.auth->valid_session(resume)) {
      authenticated = true;
      resume_token_ = resume;
      options_.auth->touch_session(resume);
    } else if (options_.auth) {
      // A session token is accepted directly; a verification code additionally
      // needs `totp` when two-factor is enabled. The temporary code is only
      // spent after both factors pass, so a typo does not burn a single-use
      // code.
      const login_result result = options_.auth->login(
          string_field(j, "token"), string_field(j, "totp"),
          /*consume=*/true);
      if (result.ok && hello_credential_may_unlock(locked_for_peer,
                                                   result.session_token)) {
        authenticated = true;
        issue_resume_token();
      } else if (result.ok) {
        // A valid session token while the host is locked: recognised, but it
        // does not unlock. Reported as `host_locked` below.
        presented_session_token = true;
      } else if (result.totp_required) {
        // Keep the connection open: the page sends another hello with the
        // six-digit code. This is not a failed attempt.
        diag().log(diag_level::info, "session.auth",
                   "hello needs the second factor",
                   {{"peer", peer_ip}, {"method", "totp"}, {"ok", "0"}});
        send_error(transport.get(), "totp_required",
                   "a six-digit two-factor code is required");
        return;
      } else if (result.totp_invalid) {
        diag().log(diag_level::warn, "session.auth", "hello rejected",
                   {{"peer", peer_ip},
                    {"method", "totp"},
                    {"ok", "0"},
                    {"locked", locked_for_peer ? "1" : "0"}});
        if (options_.events) {
          notify::session_event event;
          event.type = notify::session_event::kind::auth_failed;
          event.peer_ip = peer_ip;
          event.client = session->client_name;
          event.reason = "totp";
          options_.events->publish(std::move(event));
        }
        if (options_.lock) {
          // A wrong second factor has its own budget: it must not consume the
          // password/code budget and vice versa.
          const int delay =
              options_.lock->record_failure(peer_ip, "totp");
          if (delay != 0) {
            const bool banned = delay < 0;
            send_error(transport.get(),
                       banned ? "ip_banned" : "too_many_attempts",
                       banned
                           ? "this address is blocked"
                           : "too many failed attempts; wait before trying again");
            close_transport(transport_close::policy,
                             banned ? "ip banned" : "too many attempts");
            return;
          }
        }
        send_error(transport.get(), "invalid_totp",
                   "the six-digit code is not valid");
        close_transport(transport_close::policy,
                         "invalid two-factor code");
        return;
      }
    }
    if (!authenticated) {
      diag().log(diag_level::warn, "session.auth", "hello rejected",
                 {{"peer", peer_ip},
                  {"method", resume.empty() ? "code" : "resume"},
                  {"ok", "0"},
                  {"locked", locked_for_peer ? "1" : "0"}});
      // A locked host or a recognised (but non-unlocking) session token is not
      // a wrong credential; only report what was actually rejected.
      if (options_.events && !presented_session_token && !locked_for_peer) {
        notify::session_event event;
        event.type = notify::session_event::kind::auth_failed;
        event.peer_ip = peer_ip;
        event.client = session->client_name;
        event.reason = resume.empty() ? "code" : "resume";
        options_.events->publish(std::move(event));
      }
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        // Never the credential itself: only which one was presented, so a
        // replay that lost its code can be told from a wrong code.
        std::fprintf(stderr,
                     "host: auth failed peer=%s resume_len=%zu token_len=%zu "
                     "locked=%d\n",
                     peer_ip.c_str(), resume.size(),
                     string_field(j, "token").size(),
                     locked_for_peer ? 1 : 0);
      }
      // A recognised session token is not a failed attempt, and neither is a
      // locked host: the code was not necessarily wrong. Only a wrong
      // credential spends the per-address budget.
      if (options_.lock && !presented_session_token && !locked_for_peer) {
        const int delay = options_.lock->record_failure(peer_ip);
        if (delay != 0) {
          const bool banned = delay < 0;
          send_error(transport.get(),
                     banned ? "ip_banned" : "too_many_attempts",
                     banned ? "this address is blocked"
                            : "too many failed attempts; wait before trying again");
          close_transport(transport_close::policy,
                           banned ? "ip banned" : "too many attempts");
          return;
        }
      }
      // Locked: say so instead of blaming the code. A prior session token is
      // acknowledged in the message because the page may still hold one; the
      // remedy is the verification code either way, and the token is not
      // replayed by the page (see the frontend's host_locked handling).
      if (locked_for_peer) {
        const hello_rejection rejection = hello_rejection_for(true);
        send_error(transport.get(), rejection.code, rejection.message);
        close_transport(transport_close::policy, rejection.close_reason);
        return;
      }
      const hello_rejection rejection = hello_rejection_for(false);
      send_error(transport.get(), rejection.code, rejection.message);
      close_transport(transport_close::policy, rejection.close_reason);
      return;
    }
    diag().log(diag_level::info, "session.auth", "hello accepted",
               {{"peer", peer_ip},
                {"method", resume.empty() ? "code" : "resume"},
                {"ok", "1"},
                {"locked", locked_for_peer ? "1" : "0"}});
    const viewer_capabilities caps = read_hello_capabilities();
    // What this host registered from the viewer, after any intent stripping.
    // One line per session, so "the page says it can do X but the host
    // behaves otherwise" is answerable from the log without opening the page.
    diag().log(diag_level::info, "session.hello", "capabilities",
               {{"peer", peer_ip},
                {"shape", caps.nested_object ? "object" : "flat"},
                {"protocol",
                 session->viewer_protocol > 0
                     ? std::to_string(session->viewer_protocol)
                     : (hello_version.verdict ==
                                protocol::hello_version_verdict::invalid
                            ? std::string("unreadable")
                            : std::string("legacy"))},
                {"verdict",
                 protocol::hello_version_verdict_name(hello_version.verdict)},
                {"h264", session->h264_stream ? "1" : "0"},
                {"vp9", session->vp9_stream ? "1" : "0"},
                {"vp8", session->vp8_stream ? "1" : "0"},
                {"av1", session->av1 ? "1" : "0"},
                {"av1_stream", session->av1_stream ? "1" : "0"},
                {"webrtc", session->webrtc ? "1" : "0"},
                {"seq_clock", session->seq_clock ? "1" : "0"},
                {"tile_deflate", session->tile_deflate ? "1" : "0"},
                {"video_push", session->push_enabled ? "1" : "0"},
                {"clipboard_stream", session->clipboard_stream ? "1" : "0"},
                {"clipboard_pull", session->clipboard_pull ? "1" : "0"},
                {"clipboard_ack", session->clipboard_ack ? "1" : "0"},
                {"channels", protocol::channel_list_string(session->channels)},
                {"channels_requested",
                 protocol::channel_list_string(session->channels_requested)},
                {"channels_refused",
                 protocol::channel_list_string(
                     session->channels_declared
                         ? (session->channels_requested & ~session->channels)
                         : 0)},
                {"channels_declared",
                 session->channels_declared ? "1" : "0"},
                {"channels_unknown",
                 std::to_string(hello_channels.unknown)}});
    // A files/chat/terminal page never gets the screen or input bits, even
    // when its host-wide policy is "full". The panel routes (files, chat,
    // clipboard, terminal) keep their own bits.
    if (!intent_wants_video(session->intent)) {
      registry_->set_capabilities(
          session->id,
          session_intent_capabilities(registry_->capabilities(session->id),
                                      session->intent));
    }
    if (std::getenv("MOLINK_AV1_LOG") != nullptr) {
      std::fprintf(stderr, "host: session av1=%d\n", session->av1 ? 1 : 0);
    }
    // MOLINK_STREAM_LOG=1: what this viewer can decode, so "the host sends
    // tiles" can be told apart from "the page never asked for a stream".
    if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      std::fprintf(stderr,
                   "host: hello av1=%d av1_stream=%d "
                   "h264_stream=%d webrtc=%d video_push=%d vp9=%d vp8=%d\n",
                   session->av1 ? 1 : 0, session->av1_stream ? 1 : 0,
                   session->h264_stream ? 1 : 0,
                   session->webrtc ? 1 : 0, session->push_enabled ? 1 : 0,
                   session->vp9_stream ? 1 : 0,
                   session->vp8_stream ? 1 : 0);
    }
    if (!registry_->set_authenticated(session)) {
      diag().log(diag_level::warn, "session.reject",
                 "authenticated session limit reached",
                 {{"reason", "limit"},
                  {"scope", "authenticated"},
                  {"peer", peer_ip},
                  {"limit", std::to_string(session_registry::kMaxAuthenticated)}});
      send_error(transport.get(), "session_limit",
                 "the host has reached its authenticated session limit");
      close_transport(transport_close::policy, "session limit");
      return;
    }
    diag().log(diag_level::info, "session.open", std::string(),
               {{"peer", peer_ip},
                {"intent", session_intent_name(session->intent)},
                {"session_id", session->public_id}});
    // A session without AV1 must stop patches immediately; the supervisor
    // turns them back on once every session can decode them again. A files/
    // chat/terminal session never sees the picture at all and must not veto a
    // decoder for the desktop viewers.
    if (intent_wants_video(session->intent) && !session->av1 &&
        options_.capture) {
      options_.capture->set_av1_allowed(false);
    }
    if (locked_for_peer) options_.lock->unlock();
    if (options_.lock) {
      options_.lock->record_success(peer_ip);
      options_.lock->record_success(peer_ip, "totp");
    }
    if (options_.capture && intent_wants_video(session->intent)) {
      options_.capture->set_active(true);
      // A viewer that just joined starts on the stream, not on tiles.
      options_.capture->request_stream(10000);
    }
    send_welcome_message();
    // The peer is built after the welcome so the browser already knows the
    // ICE servers and the host's capabilities when the offer arrives. A viewer
    // that asks for WebRTC on a host with no H.264 encoder gets the welcome's
    // `webrtc=false` instead of an offer it cannot fill.
    if (session->webrtc &&
        rtc_track_usable(MOLINK_HAVE_WEBRTC != 0,
                         host_can_encode_h264_stream())) {
      start_rtc(session);
    } else if (session->webrtc) {
      diag().log(diag_level::info, "webrtc.skip", std::string(),
                 {{"session", std::to_string(session->id)},
                  {"reason", "no-h264-encoder"}});
    }
    return;
  }

  if (type == "pong") {
    // Reply to the supervisor's heartbeat or to the queue probe. The probe
    // rides behind the same queue as everything else, so the time until the
    // viewer's application echoes it back is the delay the viewer is paying.
    double stamp = 0;
    if (session && session->link_probe_ms != 0 &&
        number_field(j, "t", stamp) && stamp == session->link_probe_stamp) {
      const uint64_t now = now_ms();
      const double rtt =
          now > session->link_probe_ms
              ? static_cast<double>(now - session->link_probe_ms)
              : 0.0;
      if (!session->link_probe_answered ||
          session->link_probe_base_ms <= 0 ||
          rtt < session->link_probe_base_ms) {
        session->link_probe_base_ms = rtt;
      }
      session->link_probe_answered = true;
      session->link_probe_ms = 0;
    }
    return;
  }

  if (type == "ping") {
    send_pong(transport.get(), j);
    return;
  }

  // No-code remote access: the local user gets a dialog and decides. The
  // session stays unauthenticated (and alive) until then.
  if (type == "request-access") {
    if (session->authenticated) {
      send_welcome_message();
      return;
    }
    if (!options_.access_requests) {
      send_error(transport.get(), "approval_unavailable",
                 "access requests are unavailable");
      return;
    }
    const app_settings settings =
        options_.auth ? options_.auth->settings() : app_settings{};
    if (!settings.allow_access_requests) {
      send_error(transport.get(), "approval_disabled",
                 "remote approval is disabled on this host");
      return;
    }
    if (options_.lock && options_.lock->locked() &&
        !is_loopback_peer(peer_ip)) {
      send_error(transport.get(), "locked", "the UI is locked");
      close_transport(transport_close::policy, "locked");
      return;
    }
    if (session->access_request_id != 0) {
      uvcpp_json ack;
      ack["type"] = "access-requested";
      ack["id"] = session->access_request_id;
      send_json(transport.get(), ack);
      return;
    }
    access_request_info info;
    info.peer_ip = peer_ip;
    info.name = string_field(j, "name").substr(0, 64);
    info.client = string_field(j, "client").substr(0, 32);
    info.created_ms = now_ms();
    session->client_name =
        string_field(j, "name").substr(0, 64);
    session->client_id =
        string_field(j, "device_id").substr(0, 64);
    // A no-code session never sends a hello, so the request carries its
    // purpose too. The approved session must not start capture for a page
    // that only wants its files, chat or terminal.
    session->intent = normalize_session_intent(string_field(j, "intent"));
    // A no-code session never sends a hello, so this request carries the one
    // capability the clipboard path needs.
    session->clipboard_stream = clipboard_stream_capable(j);
    session->clipboard_pull = bool_field(j, "clipboard_pull", false);
    session->clipboard_ack = read_viewer_capabilities(j).clipboard_ack;
    const std::weak_ptr<session_controller> weak = weak_from_this();
    const uint32_t id = options_.access_requests->add(
        info,
        [weak](const std::string& policy) {
          if (auto self = weak.lock()) self->approve_access_request(policy);
        },
        [weak] {
          if (auto self = weak.lock()) self->deny_access_request();
        });
    if (id == 0) {
      send_error(transport.get(), "too_many_requests",
                 "too many pending access requests");
      return;
    }
    session->access_request_id = id;
    registry_->set_awaiting_approval(session, true);
    uvcpp_json ack;
    ack["type"] = "access-requested";
    ack["id"] = id;
    send_json(transport.get(), ack);
    return;
  }

  if (!require_auth()) {
    close_transport(transport_close::policy, "not authenticated");
    return;
  }

  auto apply_fps = [&](int fps) {
    if (fps < 1) fps = 1;
    if (fps > 60) fps = 60;
    options_.capture->set_target_fps(fps);
    return fps;
  };

  if (type == "viewer") {
    // A client-side health sample: how many frames it actually painted, how
    // many it dropped, and how many bytes it received in the last second. The
    // supervisor turns this into back-pressure for the capture.
    double fps = 0;
    double dropped = 0;
    double rx = 0;
    double rtt = 0;
    number_field(j, "fps", fps);
    number_field(j, "dropped", dropped);
    number_field(j, "rx", rx);
    number_field(j, "rtt", rtt);
    session->viewer_paint_fps = fps < 0 ? 0 : fps;
    session->viewer_dropped = dropped < 0 ? 0 : static_cast<int>(dropped);
    session->viewer_rx_rate = rx < 0 ? 0 : rx;
    session->viewer_rtt_ms = rtt < 0 ? 0 : rtt;
    session->viewer_stats_ms = now_ms();
    // A viewer reporting a slow round trip is the earliest sign of a bad
    // relay/P2P path. One line per ten seconds per host keeps it useful.
    if (rtt > 500) {
      static std::atomic<uint64_t> last_rtt_log_ms{0};
      const uint64_t now = now_ms();
      uint64_t previous = last_rtt_log_ms.load();
      if (now > previous + 10000 &&
          last_rtt_log_ms.compare_exchange_strong(previous, now)) {
        diag().log(diag_level::warn, "transport.rtt", "viewer round trip high",
                   {{"peer", peer_ip},
                    {"rtt_ms", std::to_string(static_cast<int>(rtt))},
                    {"fps", std::to_string(static_cast<int>(fps))},
                    {"dropped", std::to_string(static_cast<int>(dropped))}});
      }
    }
    return;
  }

  if (type == "viewer-frames") {
    // A painted-frame acknowledgement, the per-frame counterpart of the
    // one-second `viewer` sample. The push clock keeps at most
    // kAckWindowFrames pictures in flight, so how many the viewer has actually
    // painted is the only input that can tell "the queue is short" from "the
    // queue is one client-side buffer deep". Only a viewer that advertised
    // `frame_ack` is believed, and only forward-moving numbers count: a page
    // that reconnected starts its own numbering again.
    if (!session->frame_ack || !options_.capture) return;
    if (!require_video_intent()) return;
    double acked = -1;
    if (!number_field(j, "acked", acked) || acked < 0) return;
    const int64_t seq = static_cast<int64_t>(acked);
    if (session->last_capture_seq < 0 || seq > session->last_capture_seq) {
      // The viewer cannot have painted a picture the host has not sent, so
      // this is a stale number from a session that restarted its sequence (or
      // a frame that was refused before it left). Debug-only: one line per
      // ack would be noise at the default level.
      if (diag().would_log(diag_level::debug)) {
        diag().log(diag_level::debug, "video.ack.reject",
                   "acknowledgement outside the sent range",
                   {{"acked", std::to_string(seq)},
                    {"sent", std::to_string(session->last_capture_seq)}});
      }
      return;
    }
    if (seq <= session->viewer_ack_seq) return;
    // The acknowledgement cadence is the paint rate as the host sees it. Folded
    // over four samples: one late paint (a garbage-collection pause, a tab that
    // briefly lost focus) must not widen the send window and hand the viewer a
    // burst it cannot drain. Issue #512: the window is derived from this, so a
    // 1 fps viewer holds one picture, not the three a 30 fps viewer uses.
    const uint64_t ack_now = now_ms();
    if (session->viewer_ack_ms != 0 && ack_now > session->viewer_ack_ms) {
      const uint64_t gap = ack_now - session->viewer_ack_ms;
      session->viewer_ack_interval_ms =
          session->viewer_ack_interval_ms == 0
              ? gap
              : (session->viewer_ack_interval_ms * 3 + gap) / 4;
    }
    session->viewer_ack_seq = seq;
    session->viewer_ack_ms = ack_now;
    // The pictures this acknowledgement covers are painted now. Keeping the
    // list here (rather than in the push tick) means pull sessions get the same
    // bookkeeping, and a viewer that acks faster than the clock sends never
    // accumulates anything.
    viewer_prune_acked(session->unacked_sent, seq);
    session->unpainted_sent_frames =
        static_cast<int>(session->unacked_sent.size());
    return;
  }

  if (type == "capture-fps") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    if (!options_.capture) {
      send_error(transport.get(), "not_implemented", "capture is unavailable");
      return;
    }
    const auto fps_it = j.find("fps");
    if (fps_it == j.end() || !fps_it->is_number()) {
      send_error(transport.get(), "bad_fps", "fps must be a number");
      return;
    }
    const int fps = apply_fps(static_cast<int>(fps_it->get<double>()));
    uvcpp_json ack;
    ack["type"] = "capture-fps";
    ack["fps"] = fps;
    ack["scope"] = "global";
    send_json(transport.get(), ack);
    return;
  }

  // Viewer-owned picture preset. The viewer sends this after the welcome
  // (before the first frame) and on every change. It is deliberately not
  // written to auth settings and not broadcast to other viewers: the capture
  // is shared, but each viewer's selector stays its own.
  if (type == "session-preset") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    if (!options_.capture) {
      send_error(transport.get(), "not_implemented", "capture is unavailable");
      return;
    }
    session_preset_request request;
    request.preset = string_field(j, "preset");
    request.rate_mode = string_field(j, "rate_mode");
    request.format = string_field(j, "format");
    request.chroma = string_field(j, "chroma");
    request.codec = string_field(j, "codec");
    const auto read_int = [&j](const char* name, int& out) {
      const auto it = j.find(name);
      if (it == j.end()) return true;
      if (!it->is_number()) return false;
      out = static_cast<int>(it->get<double>());
      return true;
    };
    if (!read_int("fps", request.fps) ||
        !read_int("quality", request.quality) ||
        !read_int("bitrate_kbps", request.bitrate_kbps)) {
      send_error(transport.get(), "bad_preset",
                 "fps, quality and bitrate_kbps must be numbers");
      return;
    }
    session_preset_request resolved;
    std::string error;
    session_preset_capabilities caps;
    // Probe the encoders rather than assuming: 4:4:4 stays on the video
    // stream only when some available backend can actually carry it. With
    // today's 4:2:0 encoders normalize resolves such a request to 4:2:0
    // instead of silently disabling the stream (which is what pushed "高清"
    // onto tiles).
    caps.stream_444 = video_stream_supports_444();
    if (!normalize_session_preset(request, resolved, error, caps)) {
      send_error(transport.get(), "bad_preset", error);
      return;
    }
    // A `custom` request may name the encoder itself. The host runs one
    // encoder at a time, so honouring it is the same operation as the
    // toolbar's `stream-codec` message: pin the host preference and apply it
    // to the capture immediately. `auto` leaves the existing preference
    // alone (the advanced panel did not choose an encoder).
    std::string preference =
        options_.auth ? options_.auth->settings().stream_codec : "auto";
    const std::string host_video_mode =
        options_.auth ? options_.auth->settings().video_mode : "tiles";
    bool codec_changed = false;
    if (resolved.preset == "custom" && resolved.codec != "auto") {
      bool ok = resolved.codec == "tiles";
      if (!ok) {
        for (const video_encoder_backend& backend : video_encoder_backends()) {
          if (!backend.available) continue;
          if ((resolved.codec == "av1" && backend.av1_stream) ||
              (resolved.codec == "h264" && backend.h264_stream) ||
              (resolved.codec == "vp9" && backend.vp9_stream) ||
              (resolved.codec == "vp8" && backend.vp8_stream)) {
            ok = true;
            break;
          }
        }
      }
      if (!ok) {
        // The rest of the request (rate, QP, bitrate) is still valid. Keep it
        // and report the encoder that is actually running instead of
        // rejecting the whole picture change: the panel shows the real value
        // in its "applied" line, and a later change can pick another codec.
        diag().log(diag_level::warn, "quality.preset.codec_unavailable",
                   std::string(),
                   {{"peer", peer_ip}, {"codec", resolved.codec}});
      } else {
        const viewer_stream_codec_update update =
            resolve_viewer_stream_codec(host_video_mode, preference,
                                        resolved.codec);
        if (!update.apply_global) {
          // Stream-only host: a viewer's toolbar choice never rewrites the
          // host's saved codec. "tiles" is scoped to this session.
          session->stream_tiles = update.session_tiles;
          if (update.session_tiles) {
            session->last_capture_seq = -1;
            session->last_tile_send_ms = 0;
            if (options_.capture) {
              const uint32_t epoch = options_.capture->stream_epoch();
              session->stream_epoch = epoch;
              uvcpp_json epoch_msg;
              epoch_msg["type"] = "stream-epoch";
              epoch_msg["epoch"] = epoch;
              epoch_msg["mode"] = "tiles";
              send_json(transport.get(), epoch_msg);
            }
          }
          uvcpp_json reply;
          reply["type"] = "stream-codec";
          reply["value"] = resolved.codec;
          reply["scope"] = "session";
          send_json(transport.get(), reply);
          codec_changed = true;
        } else {
          if (options_.auth) options_.auth->set_stream_codec(resolved.codec);
          preference = resolved.codec;
          codec_changed = true;
          if (options_.capture) {
            const std::string mode =
                options_.auth ? options_.auth->settings().video_mode : "auto";
            apply_video_choice(*options_.capture, mode, resolved.codec);
          }
          // The encoder is host-global; every tab's codec selector has to
          // show the value the advanced request just pinned.
          uvcpp_json shared;
          shared["type"] = "stream-codec";
          shared["value"] = resolved.codec;
          shared["scope"] = "global";
          for (const session_info& peer : registry_->snapshot()) {
            if (!peer.authenticated) continue;
            const std::shared_ptr<session_transport> transport =
                peer.transport.lock();
            if (transport) send_json(transport.get(), shared);
          }
        }
      }
    }
    // An explicitly pinned encoder is 4:2:0. The truecolour tier asks for
    // 4:4:4 and the tile path, but the user asked for VP9 (or another
    // encoder) by name: keep the stream and reduce the colour depth. The
    // viewer's UI states this instead of the stream silently staying off.
    const bool explicit_codec = is_explicit_stream_codec(preference);
    const bool stream_only_mode =
        stream_only_for(host_video_mode, preference);
    if (explicit_codec || stream_only_mode) {
      // Every stream encoder is 4:2:0. In stream-only mode a truecolour
      // request keeps the stream at 4:2:0 and the ack below tells the viewer
      // (instead of parking the plan at unusable and falling back to tiles).
      resolved.chroma = "420";
      resolved.no_subsampling = false;
    }
    // The first preset of a session always starts from a keyframe, and a
    // preset/format/rate change rebuilds the encoder at the next frame
    // boundary (the capture thread owns it, so no half-encoded frame is
    // published). A pure fps change does not need one.
    const bool first = session->encoding_preset.empty();
    const bool reinit =
        session_preset_requires_keyframe(*options_.capture, resolved);
    // Reset every field the tier owns. This is the auto-after-truecolor fix:
    // no_subsampling is assigned from this request, never inherited, and the
    // capture's format override is re-checked against it.
    const session_preset_actual actual =
        apply_session_preset(*options_.capture, *session, resolved);
    if (first || reinit || codec_changed) options_.capture->request_keyframe();
    // A preset that may use the video stream nudges it on for a window, just
    // like the join window. Without the nudge a static screen kept the
    // capture on tiles, so switching back from truecolor to auto reported
    // "tiles 4:4:4" until something moved.
    const std::string video_mode =
        options_.auth ? options_.auth->settings().video_mode : "tiles";
    const bool stream_permitted =
        explicit_codec || (video_mode != "tiles" && preference != "tiles");
    if (!resolved.no_subsampling && stream_permitted) {
      // Ten seconds, the same window a joining viewer gets.
      constexpr uint64_t kPresetStreamMs = 10000;
      options_.capture->request_stream(kPresetStreamMs);
    }

    uvcpp_json ack;
    ack["type"] = "session-preset";
    ack["applied"] = true;
    ack["preset"] = resolved.preset;
    const std::string stream_codec = options_.capture->stream_codec_name();
    const bool streaming = stream_codec != "tiles";
    ack["actual"]["fps"] = actual.fps;
    ack["actual"]["quality"] = actual.quality;
    ack["actual"]["format"] = actual.format;
    // A stream is 4:2:0 unless the host has (and kept) a 4:4:4 encoder.
    ack["actual"]["chroma"] =
        streaming ? (resolved.chroma == "444" ? "444" : "420") : actual.chroma;
    ack["actual"]["codec"] = stream_codec;
    {
      std::vector<diag_field> fields;
      fields.push_back({"peer", peer_ip});
      fields.push_back({"preset", resolved.preset});
      fields.push_back({"fps", std::to_string(actual.fps)});
      fields.push_back({"quality", actual.quality});
      fields.push_back({"format", actual.format});
      fields.push_back({"codec", stream_codec});
      fields.push_back({"chroma", ack["actual"]["chroma"].get<std::string>()});
      fields.push_back({"encoder_rebuild", reinit ? "1" : "0"});
      fields.push_back({"first", first ? "1" : "0"});
      diag().log(diag_level::info, "quality.preset", std::string(), fields);
    }
    send_json(transport.get(), ack);
    return;
  }

  // Quality preset plus an optional capture rate. The client resolves "auto"
  // into a concrete preset, so the core only has to apply encoding knobs.
  // Both are global to the host, like the capture rate.
  if (type == "quality") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    if (!options_.capture) {
      send_error(transport.get(), "not_implemented", "capture is unavailable");
      return;
    }
    const std::string mode_name = string_field(j, "mode");
    quality_mode mode = options_.capture->quality();
    if (!mode_name.empty() && !quality_mode_from_name(mode_name, mode)) {
      send_error(transport.get(), "bad_quality",
                 "mode must be turbo, smooth, balanced, quality, ultra, lossless, raw or game");
      return;
    }
    const auto fps_it = j.find("fps");
    if (fps_it != j.end() && !fps_it->is_number()) {
      send_error(transport.get(), "bad_fps", "fps must be a number");
      return;
    }
    const quality_mode previous = options_.capture->quality();
    if (!mode_name.empty()) options_.capture->set_quality(mode);
    // A preset change is not just a knob: turbo encodes gray8, and the other
    // presets switch between BGRA/16-bit colour. Tiles the client already
    // holds keep the old format until they happen to change, so switching
    // turbo -> colour used to leave most of the screen monochrome until every
    // tile was touched. Push one full frame immediately after any change.
    if (options_.capture->quality() != previous) {
      // The preset is per viewer now; other sessions keep their own selection
      // and are not told what this one picked.
      options_.capture->request_keyframe();
    }
    int fps = 0;
    if (fps_it != j.end()) {
      fps = apply_fps(static_cast<int>(fps_it->get<double>()));
    }

    // Toolbar sliders. A field that is absent keeps the host's current value;
    // 0 (or "preset") means "follow the quality preset again".
    int qp = options_.capture->stream_qp();
    int bitrate_kbps = options_.capture->stream_bitrate_kbps();
    int rate_mode = options_.capture->stream_rate_mode_value();
    int format = options_.capture->stream_format_override();
    const auto qp_it = j.find("qp");
    if (qp_it != j.end()) {
      if (!qp_it->is_number() || qp_it->get<double>() < 0 ||
          qp_it->get<double>() > 63) {
        send_error(transport.get(), "bad_qp", "qp must be 0..63");
        return;
      }
      qp = static_cast<int>(qp_it->get<double>());
    }
    const auto bitrate_it = j.find("bitrate_kbps");
    if (bitrate_it != j.end()) {
      if (!bitrate_it->is_number() || bitrate_it->get<double>() < 0 ||
          bitrate_it->get<double>() > 60000) {
        send_error(transport.get(), "bad_bitrate",
                   "bitrate_kbps must be 0..60000");
        return;
      }
      bitrate_kbps = static_cast<int>(bitrate_it->get<double>());
    }
    std::string rate_name = string_field(j, "rate_mode");
    if (!rate_name.empty()) {
      if (rate_name == "auto") {
        rate_mode = 0;
      } else if (rate_name == "cq") {
        rate_mode = 1;
      } else if (rate_name == "cbr") {
        rate_mode = 2;
      } else {
        send_error(transport.get(), "bad_rate_mode",
                   "rate_mode must be auto, cq or cbr");
        return;
      }
    }
    std::string format_name = string_field(j, "format");
    if (!format_name.empty()) {
      if (format_name == "preset") {
        format = -1;
      } else {
        tile_format parsed;
        if (!tile_format_from_name(format_name, parsed)) {
          send_error(transport.get(), "bad_format",
                     "format must be gray8, rgb565, rgb24, bgra or preset");
          return;
        }
        format = static_cast<int>(parsed);
      }
    }
    const bool knobs_changed =
        qp != options_.capture->stream_qp() ||
        bitrate_kbps != options_.capture->stream_bitrate_kbps() ||
        rate_mode != options_.capture->stream_rate_mode_value() ||
        format != options_.capture->stream_format_override();
    options_.capture->set_stream_overrides(qp, bitrate_kbps, rate_mode, format);
    // Deliberately not persisted through auth->set_stream_overrides: these
    // are the viewer's live knobs and must not become the host's settings.
    if (knobs_changed || options_.capture->quality() != previous) {
      // A new format or rate mode re-initialises the encoder and the client
      // must paint from a keyframe.
      options_.capture->request_keyframe();
    }
    const tile_format effective_format = options_.capture->quality_format();
    uvcpp_json ack;
    ack["type"] = "quality";
    ack["mode"] = quality_mode_name(options_.capture->quality());
    ack["format"] = tile_format_name(effective_format);
    ack["qp"] = options_.capture->stream_qp();
    ack["bitrate_kbps"] = options_.capture->stream_bitrate_kbps();
    ack["rate_mode"] = options_.capture->stream_rate_mode_value() == 1
                           ? "cq"
                           : (options_.capture->stream_rate_mode_value() == 2
                                  ? "cbr"
                                  : "auto");
    ack["scope"] = "viewer";
    if (fps != 0) ack["fps"] = fps;
    {
      std::vector<diag_field> fields;
      fields.push_back({"peer", peer_ip});
      fields.push_back({"mode", quality_mode_name(options_.capture->quality())});
      fields.push_back({"format", tile_format_name(effective_format)});
      fields.push_back({"qp", std::to_string(options_.capture->stream_qp())});
      fields.push_back(
          {"kbps", std::to_string(options_.capture->stream_bitrate_kbps())});
      fields.push_back({"rate", ack["rate_mode"].get<std::string>()});
      fields.push_back({"changed", knobs_changed ? "1" : "0"});
      if (fps != 0) fields.push_back({"fps", std::to_string(fps)});
      diag().log(diag_level::info, "quality.apply", std::string(), fields);
    }
    send_json(transport.get(), ack);
    return;
  }

  if (type == "display") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    if (!options_.capture) {
      send_error(transport.get(), "not_implemented", "capture is unavailable");
      return;
    }
    const auto index_it = j.find("index");
    if (index_it == j.end() || !index_it->is_number()) {
      send_error(transport.get(), "bad_display", "index must be a number");
      return;
    }
    const int index = static_cast<int>(index_it->get<double>());
    const std::vector<display_info> displays = options_.capture->displays();
    if (index < 0 || index >= static_cast<int>(displays.size()) ||
        !options_.capture->select_display(index)) {
      send_error(transport.get(), "bad_display", "unknown monitor index");
      return;
    }
    const display_info& target = displays[static_cast<std::size_t>(index)];
    // The capture target is host-wide, so a switch is worth a line of its own:
    // "the viewer was looking at the wrong screen" is otherwise untraceable
    // after the fact, since the welcome only shows the state at connect time.
    diag().log(diag_level::info, "display.select", std::string(),
               {{"peer", peer_ip},
                {"index", std::to_string(index)},
                {"name", target.name},
                {"width", std::to_string(target.width)},
                {"height", std::to_string(target.height)}});
    if (options_.input) {
      options_.input->set_display_rect(target.x, target.y, target.input_width,
                                       target.input_height);
    }
    // A switch is a host-wide event, so it goes out from the handler that
    // performed it: the viewer that asked gets its acknowledgement and every
    // other viewer hears the new index on the same tick. Leaving that to the
    // supervisor's one-second poll made peers learn late, and a supervisor
    // busy elsewhere could miss the change for as long as the request stayed
    // unacknowledged. Recording the index first keeps that poll from sending
    // the same switch a tick later.
    const uvcpp_json message = display_change_json(
        index, target.width, target.height, target.scale, target.primary,
        displays, "switch");
    if (options_.display_index) options_.display_index->store(index);
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated) continue;
      const std::shared_ptr<session_info> live = registry_->find(peer.id);
      if (!live) continue;
      const std::shared_ptr<session_transport> peer_transport =
          live->transport.lock();
      if (peer_transport) send_json(peer_transport.get(), message);
    }
    return;
  }

  // Real-time clipboard sync. The core applies the text to the host
  // clipboard and relays it to the active session, keeping the origin chain
  // so nested sessions cannot echo it back.
  if (type == "clipboard-sync") {
    if (!require_auth()) {
      close_transport(transport_close::policy, "not authenticated");
      return;
    }
    if (!require_cap(capability::clipboard_write)) return;
    if (!require_channel(protocol::session_channel::clipboard)) return;
    const std::string text = string_field(j, "text");
    if (text.empty() || text.size() > 192 * 1024) return;
    // The viewer's local copy may carry its `text/html` flavour as well, so a
    // rich selection copied on the viewer machine pastes with formatting on
    // the host. `text` stays the identity of the copy: the hash, the per
    // session echo table and the local write guard are all keyed on it. A
    // fragment that is empty, over the cap or offered to a host whose backend
    // cannot publish rich text is dropped instead of failing the whole sync —
    // the text still arrives, exactly like a plain-text copy.
    std::string html = string_field(j, "html");
    // Why a fragment the viewer sent did not reach the clipboard, as the
    // receipt below reports it: "" when it landed, otherwise the same words
    // the diag line and the counters use.
    std::string html_dropped;
    const bool host_rich_text =
        options_.clipboard != nullptr && options_.clipboard->supports_rich_text();
    if (!html.empty() &&
        (html.size() > kMaxClipboardHtmlBytes || !host_rich_text)) {
      const bool too_large = html.size() > kMaxClipboardHtmlBytes;
      html_dropped = too_large ? "too_large" : "no_rich_text";
      // Count it: the plain text still lands, so this is the difference between
      // "the copy arrived as plain text" and "the copy never arrived" when a
      // user reports lost formatting.
      clipboard_sync_counters& counters = clipboard_counters();
      if (too_large) {
        counters.html_dropped_too_large.fetch_add(1, std::memory_order_relaxed);
      } else {
        counters.html_dropped_no_rich_text.fetch_add(1,
                                                     std::memory_order_relaxed);
      }
      diag().log(diag_level::info, "clipboard.sync.html_dropped", std::string(),
                 {{"peer", peer_ip},
                  {"bytes", std::to_string(html.size())},
                  {"reason", too_large ? "too_large" : "no_rich_text"}});
      html.clear();
    }
    const std::string hash = clipboard_hash(text);
    const std::string key = clipboard_text_key(hash, text.size());
    const uint64_t now = now_ms();
    if (g_clipboard_echoes.suppress(session->id, key, now)) {
      // We delivered this value to this viewer; its poll is echoing it. Drop
      // it here, per session, so the other viewer's identical copy still
      // travels.
      diag().log(diag_level::info, "clipboard.sync", std::string(),
                 {{"peer", peer_ip},
                  {"direction", "echo"},
                  {"bytes", std::to_string(text.size())}});
      return;
    }

    std::string chain = string_field(j, "chain");
    const std::string& device = options_.device_id;
    if (!device.empty() &&
        ("," + chain + ",").find("," + device + ",") != std::string::npos) {
      return;
    }
    if (!device.empty()) {
      chain = chain.empty() ? device : chain + "," + device;
    }

    if (options_.clipboard) {
      if (html.empty()) {
        options_.clipboard->set_text(text);
      } else {
        options_.clipboard->set_rich_text(text, html);
      }
      // One applied copy, and its formatting when it survived the caps above.
      // Counted here rather than at the top of the branch: a copy dropped as an
      // echo never reaches the local clipboard, so it must not look applied.
      clipboard_sync_counters& counters = clipboard_counters();
      counters.applied.fetch_add(1, std::memory_order_relaxed);
      if (!html.empty()) {
        counters.applied_rich.fetch_add(1, std::memory_order_relaxed);
      }
    }
    clipboard_reset_files_signature();
    g_clipboard_echoes.remember(session->id, key,
                                clipboard_echo_direction::received, now);
    // The watcher this write triggers may not be synchronous (X11 polls), so
    // stop both the watcher and the periodic path from announcing the same
    // value as a local copy. This is a one-shot echo guard, not a "content
    // unchanged" rule: a later genuine copy of the same text still travels.
    clipboard_note_last_text(key);
    clipboard_note_local_write(key);
    {
      // Length only: the text itself never reaches the log.
      std::vector<diag_field> fields;
      fields.push_back({"peer", peer_ip});
      fields.push_back({"direction", "in"});
      fields.push_back({"bytes", std::to_string(text.size())});
      fields.push_back({"html_bytes", std::to_string(html.size())});
      diag().log(diag_level::info, "clipboard.sync", std::string(), fields);
    }

    // The receipt, for a viewer that said it understands it: one answer per
    // copy, carrying what the aggregate counters in /api/stats can only show
    // as totals. `html_dropped` names the cap that cost the formatting, so the
    // page can tell the user instead of leaving them to notice a paste that
    // lost its bold. Sent after the local write, never for an echo or a copy
    // with no clipboard backend — those were not applied, and saying they were
    // would be worse than saying nothing.
    if (options_.clipboard != nullptr && session->clipboard_ack) {
      uvcpp_json receipt;
      receipt["type"] = "clipboard";
      receipt["action"] = "applied";
      receipt["text_bytes"] = static_cast<unsigned long long>(text.size());
      receipt["html_bytes"] = static_cast<unsigned long long>(html.size());
      if (!html_dropped.empty()) receipt["html_dropped"] = html_dropped;
      send_json(transport.get(), receipt);
      diag().log(diag_level::info, "clipboard.sync.ack", std::string(),
                 {{"peer", peer_ip},
                  {"text_bytes", std::to_string(text.size())},
                  {"html_bytes", std::to_string(html.size())},
                  {"html_dropped", html_dropped}});
    }
    const clipboard_route route =
        clipboard_active_route(registry_, clipboard_allow_broadcast(options_.auth));
    log_clipboard_route(route, "relay", "kind", "text");
    for (uint32_t id : route.targets) {
      if (id == session->id) continue;
      const std::shared_ptr<session_info> peer = registry_->find(id);
      if (!peer || !peer->authenticated) continue;
      std::shared_ptr<session_transport> transport = peer->transport.lock();
      if (!transport) continue;
      if (g_clipboard_echoes.suppress(id, key, now)) {
        diag().log(diag_level::debug, "clipboard.announce", std::string(),
                   {{"target", std::to_string(id)},
                    {"direction", "echo"},
                    {"kind", "text"}});
        continue;
      }
      g_clipboard_echoes.remember(id, key,
                                  clipboard_echo_direction::delivered, now);
      uvcpp_json out;
      out["type"] = "clipboard-sync";
      out["text"] = text;
      out["hash"] = hash;
      out["chain"] = chain;
      // The formatting travels with the value, so the next viewer pastes the
      // same rich selection this one copied.
      if (!html.empty()) out["html"] = html;
      send_json(transport.get(), out);
    }
    return;
  }

  if (type == "display-mode") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    if (!options_.capture) {
      send_error(transport.get(), "not_implemented", "capture is unavailable");
      return;
    }
    const auto width_it = j.find("width");
    const auto height_it = j.find("height");
    if (width_it == j.end() || height_it == j.end() ||
        !width_it->is_number() || !height_it->is_number()) {
      send_error(transport.get(), "bad_display_mode",
                 "width and height must be numbers");
      return;
    }
    const int width = static_cast<int>(width_it->get<double>());
    const int height = static_cast<int>(height_it->get<double>());
    if (width < 320 || height < 240 || width > 16384 || height > 16384) {
      send_error(transport.get(), "bad_display_mode",
                 "display mode out of range");
      return;
    }
    if (!options_.capture->supports_display_mode()) {
      send_error(transport.get(), "display_mode_unsupported",
                 "this capture path cannot change the display mode");
      return;
    }
    const uint64_t requested_ms = now_ms();
    const uint64_t previous_ms = g_last_display_mode_ms.load();
    if (previous_ms != 0 && requested_ms > previous_ms &&
        requested_ms - previous_ms < kDisplayModeCooldownMs) {
      send_error(transport.get(), "display_mode_busy",
                 "wait before changing the display mode again");
      return;
    }
    g_last_display_mode_ms.store(requested_ms);
    if (!options_.capture->set_display_mode(static_cast<uint16_t>(width),
                                            static_cast<uint16_t>(height))) {
      send_error(transport.get(), "display_mode_failed",
                 "the capture backend or display driver rejected this mode");
      return;
    }
    options_.capture->request_keyframe();
    uvcpp_json ack;
    ack["type"] = "display-mode";
    ack["width"] = width;
    ack["height"] = height;
    send_json(transport.get(), ack);
    return;
  }

  if (type == "clipboard") {
    if (!require_channel(protocol::session_channel::clipboard)) return;
    if (!options_.clipboard || !options_.clipboard->available()) {
      send_error(transport.get(), "not_implemented",
                 "clipboard is unavailable on this host");
      return;
    }
    const std::string action = string_field(j, "action");
    if ((action == "files" || action == "get") &&
        !require_cap(capability::clipboard_read)) {
      return;
    }
    if (action == "set" && !require_cap(capability::clipboard_write)) {
      return;
    }
    if (action == "files") {
      // Current Explorer file list. Clients use the transfer channel to pull
      // the contents; this only describes what is on the clipboard.
      auto target = transport;
      auto post = options_.post;
      options_.clipboard->request_files(
          [target, post](std::vector<clipboard_file> files) {
            diag().log(diag_level::info, "clipboard.files",
                       std::string(),
                       {{"count", std::to_string(files.size())}});
            uvcpp_json list = uvcpp_json::array();
            for (const clipboard_file& file : files) {
              uvcpp_json item;
              item["name"] = file.name;
              item["path"] = file.path;
              item["size"] = file.size;
              list.push_back(std::move(item));
            }
            uvcpp_json out;
            out["type"] = "clipboard";
            out["action"] = "files";
            out["files"] = std::move(list);
            if (!post) {
              send_json(target.get(), out);
              return;
            }
            post([target, out] { send_json(target.get(), out); });
          });
      return;
    }
    if (action == "set") {
      std::string text_value = string_field(j, "text");
      std::string html_value = string_field(j, "html");
      constexpr std::size_t kMaxText = 192 * 1024;
      if (text_value.size() > kMaxText) {
        send_error(transport.get(), "clipboard_too_large",
                   "clipboard text exceeds 192 KiB");
        return;
      }
      if (html_value.size() > kMaxClipboardHtmlBytes) {
        send_error(transport.get(), "clipboard_too_large",
                   "clipboard html exceeds 512 KiB");
        return;
      }
      diag().log(diag_level::info, "clipboard.set", std::string(),
                 {{"peer", peer_ip},
                  {"direction", "in"},
                  {"bytes", std::to_string(text_value.size())},
                  {"html_bytes", std::to_string(html_value.size())}});
      const std::string stored_hash = clipboard_hash(text_value);
      const std::string key =
          clipboard_text_key(stored_hash, text_value.size());
      g_clipboard_echoes.remember(session->id, key,
                                  clipboard_echo_direction::received,
                                  now_ms());
      clipboard_note_last_text(key);
      const bool rich = !html_value.empty();
      if (html_value.empty()) {
        options_.clipboard->set_text(std::move(text_value));
      } else {
        options_.clipboard->set_rich_text(std::move(text_value),
                                          std::move(html_value));
      }
      // Same counters as `clipboard-sync`: this is another way a viewer's copy
      // reaches the host clipboard, and the panel should not have to know which
      // message carried it.
      clipboard_sync_counters& counters = clipboard_counters();
      counters.applied.fetch_add(1, std::memory_order_relaxed);
      if (rich) counters.applied_rich.fetch_add(1, std::memory_order_relaxed);
      clipboard_reset_files_signature();
      return;
    }
    if (action == "get") {
      auto registry_ref = registry_;
      auto post = options_.post;
      const uint32_t session_id = session->id;
      options_.clipboard->request_rich_text(
          [registry_ref, post, session_id](clipboard_rich_text value) {
            if (!post) return;
            post([registry_ref, session_id, value = std::move(value)] {
              const auto live = registry_ref->find(session_id);
              if (!live) return;
              const std::shared_ptr<session_transport> transport =
                  live->transport.lock();
              if (!transport) return;
              diag().log(diag_level::info, "clipboard.get", std::string(),
                         {{"bytes", std::to_string(value.text.size())},
                          {"html_bytes", std::to_string(value.html.size())}});
              uvcpp_json reply;
              reply["type"] = "clipboard";
              reply["text"] = value.text;
              if (!value.html.empty()) {
                // Only sent when the owner actually published the flavour, so
                // an old viewer never has to test for an empty field.
                reply["html"] = value.html;
              }
              send_json(transport.get(), reply);
            });
          });
      return;
    }
    send_error(transport.get(), "bad_clipboard", "action must be set or get");
    return;
  }

  if (type == "request-frame") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    // A polling client is proof that someone is watching. Ensure the capture
    // thread is awake even if the periodic registry check has not run yet;
    // otherwise the first request can be answered with empty frames only.
    if (options_.capture) options_.capture->set_active(true);
    maybe_send_cursor(transport.get(), session, options_);
    send_capture_frame(transport.get(), session, options_);
    send_tile_seq(transport.get(), session, options_);
    return;
  }

  if (type == "request-tiles") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    std::vector<tile_rect> rects;
    const auto tiles = j.find("tiles");
    if (tiles != j.end() && tiles->is_array()) {
      // The viewer merges adjacent stale cells into rectangles and sends all
      // of them in one message. The old 64-rect cap silently dropped the rest
      // on a 1080p grid (15x9 = 135 cells); keep only a generous protocol
      // bound so a malformed client cannot allocate unboundedly.
      constexpr std::size_t kMaxTileRequestRects = 4096;
      for (const auto& item : *tiles) {
        if (rects.size() >= kMaxTileRequestRects) break;
        double x = 0;
        double y = 0;
        double w = 0;
        double h = 0;
        if (!number_field(item, "x", x) || !number_field(item, "y", y) ||
            !number_field(item, "w", w) || !number_field(item, "h", h)) {
          continue;
        }
        rects.push_back({static_cast<int>(x), static_cast<int>(y),
                         static_cast<int>(w), static_cast<int>(h)});
      }
    }
    if (std::getenv("MOLINK_AV1_LOG") != nullptr) {
      std::fprintf(stderr, "host: request-tiles for %zu rect(s)\n", rects.size());
    }
    if (options_.capture && !rects.empty()) {
      // Do not answer synchronously. Mark the cells as dirty blocks; the next
      // normal frame (capture change or the one-second tile heartbeat) merges
      // them with whatever changed and compresses one packet. A static screen
      // wakes through request_tiles() so the repair still lands within 1 s.
      options_.capture->set_active(true);
      options_.capture->request_tiles(rects);
    }
    return;
  }

  if (type == "rtc-answer") {
    if (!require_auth()) return;
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
#if MOLINK_HAVE_WEBRTC
    if (session->rtc) {
      std::string rtc_error;
      if (!session->rtc->accept_answer(string_field(j, "sdp"), &rtc_error) &&
          !rtc_error.empty()) {
        std::fprintf(stderr, "webrtc: answer rejected: %s\n",
                     rtc_error.c_str());
      }
    }
#endif
    return;
  }

  if (type == "rtc-ice") {
    if (!require_auth()) return;
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
#if MOLINK_HAVE_WEBRTC
    if (session->rtc) {
      session->rtc->add_remote_candidate(string_field(j, "candidate"),
                                         string_field(j, "mid"));
    }
#endif
    return;
  }

  // Host-global video path, the session-scoped twin of POST /api/settings
  // `video_mode`: the native shell has no HTTP client and the web's settings
  // page is not available to it, so the mode travels over the same socket the
  // picture does.
  if (type == "video-mode") {
    if (!require_auth()) return;
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    const std::string value = string_field(j, "value");
    if (!options_.auth || !options_.auth->set_video_mode(value)) {
      send_error(transport.get(), "bad_video_mode",
                 "expected auto, stream or tiles");
      return;
    }
    // Broadcast the normalised mode: an older client may still send "mixed",
    // which is the adaptive path now.
    const std::string mode = normalize_video_mode(value);
    if (options_.capture) {
      // "stream" pins the video path and "tiles" disables it; "auto" leaves
      // stream_always_ false so the supervisor's stream_policy decides. A
      // tiles codec preference still wins over the stream mode: it is the
      // viewer's manual choice from the toolbar. Apply the whole choice here
      // (flags, per-codec allow bits and the stream nudge) so it is
      // equivalent to saving the same values on the settings page.
      const std::string preference = options_.auth->settings().stream_codec;
      apply_video_choice(*options_.capture, mode, preference);
    }
    uvcpp_json shared;
    shared["type"] = "video-mode";
    shared["value"] = mode;
    shared["scope"] = "global";
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated) continue;
      const std::shared_ptr<session_transport> transport =
          peer.transport.lock();
      if (transport) send_json(transport.get(), shared);
    }
    return;
  }

  if (type == "stream-codec") {
    if (!require_auth()) return;
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    const std::string value = string_field(j, "value");
    // Only codecs this host can actually encode are accepted, plus "auto"
    // and the explicit "tiles" (never stream).
    bool ok = value == "auto" || value == "tiles";
    if (!ok) {
      for (const video_encoder_backend& backend : video_encoder_backends()) {
        if (!backend.available) continue;
        if ((value == "av1" && backend.av1_stream) ||
            (value == "h264" && backend.h264_stream) ||
            (value == "vp9" && backend.vp9_stream) ||
            (value == "vp8" && backend.vp8_stream)) {
          ok = true;
          break;
        }
      }
    }
    if (!ok) {
      send_error(transport.get(), "bad_codec",
                 "this host cannot encode that codec");
      return;
    }
    const std::string host_video_mode =
        options_.auth ? options_.auth->settings().video_mode : "tiles";
    const std::string host_preference =
        options_.auth ? options_.auth->settings().stream_codec : "auto";
    const viewer_stream_codec_update update =
        resolve_viewer_stream_codec(host_video_mode, host_preference, value);
    if (!update.apply_global) {
      // Stream-only host: the toolbar "平铺" choice belongs to this viewer
      // alone. It must not rewrite the host's saved stream_codec, pull other
      // sessions off the stream, or stop the capture from streaming.
      session->stream_tiles = update.session_tiles;
      const uint32_t epoch =
          options_.capture ? options_.capture->stream_epoch() : 0;
      if (update.session_tiles) {
        session->last_capture_seq = -1;
        session->last_tile_send_ms = 0;
        session->stream_epoch = epoch;
        uvcpp_json epoch_msg;
        epoch_msg["type"] = "stream-epoch";
        epoch_msg["epoch"] = epoch;
        epoch_msg["mode"] = "tiles";
        send_json(transport.get(), epoch_msg);
      } else {
        // Back to the shared video path: drop the tile state and wait for a
        // fresh stream keyframe under a video epoch.
        session->has_image = false;
        session->last_capture_seq = -1;
        session->stream_epoch = epoch;
        uvcpp_json epoch_msg;
        epoch_msg["type"] = "stream-epoch";
        epoch_msg["epoch"] = epoch;
        epoch_msg["mode"] = "video";
        send_json(transport.get(), epoch_msg);
        if (options_.capture) options_.capture->request_keyframe();
      }
      uvcpp_json reply;
      reply["type"] = "stream-codec";
      reply["value"] = value;
      reply["scope"] = "session";
      send_json(transport.get(), reply);
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr,
                     "host: stream-codec session=%u value=%s scope=session "
                     "video_mode=%s stream_tiles=%d\n",
                     session->id, value.c_str(), host_video_mode.c_str(),
                     update.session_tiles ? 1 : 0);
      }
      diag().log(diag_level::info, "video.mode", "viewer tile preference",
                 {{"session_id", std::to_string(session->id)},
                  {"value", value},
                  {"scope", "session"}});
      return;
    }
    if (options_.auth) options_.auth->set_stream_codec(value);
    // A codec (or path) switch has to be visible at once. Apply it to the
    // capture here instead of waiting for the supervisor's one-second tick;
    // the supervisor still re-reads the preference every tick, so the change
    // takes effect without reconnecting and is corrected if another viewer
    // cannot decode a codec. Picking "tiles" is a request to stop streaming,
    // so it releases stream_always_ and skips the stream nudge.
    if (options_.capture) {
      const std::string mode = options_.auth->settings().video_mode;
      apply_video_choice(*options_.capture, mode, value);
    }
    // The preference is host-global: every tab has to show the same value or
    // the last writer wins forever.
    uvcpp_json shared;
    shared["type"] = "stream-codec";
    shared["value"] = value;
    shared["scope"] = "global";
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated) continue;
      const std::shared_ptr<session_transport> transport =
          peer.transport.lock();
      if (transport) send_json(transport.get(), shared);
    }
    return;
  }

  if (type == "request-keyframe") {
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    // MOLINK_STREAM_LOG=1: a viewer whose decoder works asks for a keyframe a
    // few times per session; one that cannot decode asks every throttle tick
    // (300 ms), which is a very different rate.
    if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      std::fprintf(stderr, "host: request-keyframe\n");
    }
    // A keyframe costs the capture a full-screen encode and is broadcast to
    // every viewer, so one struggling decoder must not turn the whole host
    // into a keyframe pump. The client already throttles to 300 ms; this is
    // the same one-per-second budget the replay path uses.
    //
    // The first request of a session is exempt. An internal recovery path
    // (the session start, a refused frame, a replayed delta) can set the same
    // timestamp moments before, and swallowing the viewer's first explicit
    // request then leaves it rejecting every delta for a full second -- the
    // field "stream reject no-keyframe key=0" loop.
    const uint64_t now = now_ms();
    const bool first_request = !session->keyframe_request_seen;
    session->keyframe_request_seen = true;
    if (!first_request && session->last_keyframe_request_ms != 0 &&
        now - session->last_keyframe_request_ms < 1000) {
      return;
    }
    session->last_keyframe_request_ms = now;
    if (options_.capture) options_.capture->request_keyframe();
    return;
  }

  // A pushed viewer switches the clock off when it stops being the one
  // looking at the picture -- a background tab, or a window that lost focus.
  // It then falls back to its own (much slower) pull until it turns the clock
  // back on. Without this a hidden tab keeps receiving full-rate frames.
  if (type == "video-push") {
    if (!require_auth()) return;
    if (!require_cap(capability::screen)) return;
    if (!require_video_intent()) return;
    // Frames the viewer skipped while it was pulling are repaired by the
    // sequence map and tile clock like any other gap, so turning the clock
    // back on does not need a keyframe.
    const bool foreground = bool_field(j, "on", false);
    const uint64_t now = now_ms();
    // The lease is the only foreground signal. `on` also turns the clock on
    // (a client asking for frames is not watching a hidden window), and
    // `off` turns it back off; but hello's video_push never touches the
    // lease, so an old client cannot name itself visible without saying so.
    const bool was_foreground =
        clipboard_foreground_active(session->foreground_hint_ms, now);
    session->push_enabled = foreground;
    session->foreground_hint_ms = foreground ? now : 0;
    if (foreground) {
      session->last_input_ms = now;
      // The viewer just named this tab/window as the one on screen. Push the
      // current host clipboard once, so a copy made while another tab was
      // active is available immediately instead of after the next copy. A
      // renewal (already fresh) must not re-send it.
      if (!was_foreground) announce_current_clipboard("switch");
    }
    return;
  }

  if (type == "call") {
    if (!require_auth()) return;
    if (!intent_wants_video(session->intent)) {
      send_error(transport.get(), "intent_mismatch",
                 "a panel-only session cannot start a voice call");
      return;
    }
    if (!require_cap(capability::audio)) return;
    if (!options_.call) {
      send_error(transport.get(), "call_unavailable",
                 "voice calls are unavailable on this host");
      return;
    }
    const std::string action = string_field(j, "action");
    if (action == "invite") {
      std::string call_error;
      if (!options_.call->invite(session->id, call_error)) {
        send_error(transport.get(), "call_busy", call_error);
      }
    } else if (action == "hangup") {
      options_.call->hangup(session->id);
    }
    return;
  }

  if (type == "audio") {
    if (!require_auth()) return;
    if (!require_cap(capability::audio)) return;
    if (!require_channel(protocol::session_channel::audio)) return;
    if (!intent_wants_video(session->intent)) {
      send_error(transport.get(), "intent_mismatch",
                 "a panel-only session has no picture to accompany audio");
      return;
    }
    const std::string action = string_field(j, "action");
    if (!options_.audio || !options_.audio->available()) {
      send_error(transport.get(), "audio_unavailable",
                 "audio capture is unavailable on this host");
      return;
    }
    if (action == "start") {
      if (audio_subscription_ != 0) return;
      const bool opus =
          session->audio_opus && options_.audio->opus_available();
      std::weak_ptr<session_controller> weak = weak_from_this();
      auto post = options_.post;
      std::string audio_error;
      if (opus) {
        audio_subscription_ = options_.audio->subscribe_opus(
            [weak, post](audio_opus_packet packet, bool resume) {
              auto deliver = [weak, packet = std::move(packet), resume]() mutable {
                if (auto self = weak.lock()) {
                  self->send_audio_opus(std::move(packet), resume);
                }
              };
              if (post) {
                post(std::move(deliver));
              } else {
                deliver();
              }
            },
            audio_error);
      } else {
        audio_subscription_ = options_.audio->subscribe(
            [weak, post](audio_pcm_ptr pcm, bool resume) {
              auto deliver = [weak, pcm = std::move(pcm), resume]() mutable {
                if (auto self = weak.lock()) {
                  self->send_audio(std::move(pcm), resume);
                }
              };
              if (post) {
                post(std::move(deliver));
              } else {
                deliver();
              }
            },
            audio_error);
      }
      if (audio_subscription_ == 0) {
        send_error(transport.get(), "audio_failed",
                   audio_error.empty() ? "audio subscription failed"
                                       : audio_error);
        return;
      }
      const audio_format format = options_.audio->format();
      uvcpp_json reply;
      reply["type"] = "audio";
      reply["action"] = "started";
      reply["sample_rate"] = format.sample_rate;
      reply["rate"] = format.sample_rate;
      reply["channels"] = format.channels;
      reply["bits"] = format.bits;
      reply["codec"] = opus ? "opus" : "pcm";
      if (opus) {
        reply["bitrate"] = options_.audio->opus_bitrate();
        reply["frame_ms"] = 20;
      }
      send_json(transport.get(), reply);
    } else if (action == "stop") {
      if (audio_subscription_ != 0 && options_.audio) {
        options_.audio->unsubscribe(audio_subscription_);
        audio_subscription_ = 0;
      }
      uvcpp_json reply;
      reply["type"] = "audio";
      reply["action"] = "stopped";
      send_json(transport.get(), reply);
    }
    return;
  }

  if (type == "chat") {
    if (!require_auth()) return;
    if (!require_cap(capability::chat)) return;
    if (!require_channel(protocol::session_channel::chat)) return;
    const std::string action = string_field(j, "action");
    if (action == "history") {
      chat_history();
    } else if (action == "send") {
      const std::string text = string_field(j, "text");
      if (text.empty() || text.size() > 4096) {
        send_error(transport.get(), "bad_chat",
                   "chat text must be 1..4096 bytes");
        return;
      }
      if (options_.chat) {
        const std::string name =
            session->client_name.empty() ? peer_ip : session->client_name;
        options_.chat->post("remote", text, name, session->client_id,
                            session->id);
      }
    }
    return;
  }

  if (type == "forward-open" || type == "forward-close") {
    if (!require_auth()) return;
    // The host object checks `port_forward_enabled` for every open and
    // answers a disabled request with forward-open-fail.
    if (forward_host_) forward_host_->on_control(text);
    return;
  }

  if (type == "file") {
    if (!require_auth()) return;
    if (!files_) return;
    const std::string action = string_field(j, "action");
    // The `file` message carries two channels' traffic: file transfer itself
    // and the clipboard file flow (`clipboard-pull` and friends, which move a
    // file that was copied on the host). A session that never negotiated the
    // channel is answered in the shape that panel understands, instead of the
    // message being silently dropped.
    const bool clipboard_action =
        action == "clipboard-pull" || action == "clipboard-offer" ||
        action == "clipboard-set" || action == "clipboard-fetch-failed";
    const protocol::session_channel channel =
        clipboard_action ? protocol::session_channel::clipboard
                         : protocol::session_channel::files;
    if (!protocol::channel_enabled(session->channels, channel)) {
      const std::string message =
          std::string("this session did not negotiate the ") +
          protocol::channel_name(channel) + " channel";
      uvcpp_json out;
      out["type"] = "file";
      out["action"] = action;
      out["ok"] = false;
      out["code"] = "channel_off";
      out["message"] = message;
      send_json(transport.get(), out);
      diag().log(diag_level::warn, "file.channel.error", message,
                 {{"peer", peer_ip},
                  {"action", action},
                  {"channel", protocol::channel_name(channel)}});
      return;
    }
    // File browsing/downloading and uploading are separate grants: a "view
    // only" session may do neither, and "assist" may only use the keyboard.
    const bool file_write =
        action == "offer" || action == "mkdir" || action == "complete" ||
        action == "cancel";
    const bool file_read =
        action == "browse" || action == "request" || action == "pull" ||
        action == "clipboard-pull" || action == "clipboard-fetch-failed";
    if (file_write && !require_cap(capability::files_write)) return;
    if (file_read && !require_cap(capability::files_read)) return;
    if ((action == "clipboard-offer" || action == "clipboard-set") &&
        !require_cap(capability::clipboard_write)) {
      return;
    }
    uint32_t id = 0;
    if (const auto it = j.find("id");
        it != j.end() && it->is_number()) {
      id = static_cast<uint32_t>(it->get<uint64_t>());
    }
    if (action == "clipboard-pull") {
      // A viewer is downloading a file that was copied on this host (possibly
      // inside a nested RDP session). Re-enumerate CF_HDROP *now*: RDP
      // redirection replaces its temporary files, so a path cached at
      // announcement time may already be gone.
      uint64_t offset = 0;
      uint64_t length = kClipboardPullChunkBytes;
      if (const auto it = j.find("offset");
          it != j.end() && it->is_number()) {
        const double value = it->get<double>();
        if (value >= 0) offset = static_cast<uint64_t>(value);
      }
      if (const auto it = j.find("length");
          it != j.end() && it->is_number()) {
        const double value = it->get<double>();
        if (value > 0) length = static_cast<uint64_t>(value);
      }
      if (length > kClipboardPullChunkBytes) length = kClipboardPullChunkBytes;
      const uint32_t file_id = id;
      const uint64_t pull_started_ms = now_ms();
      {
        std::vector<diag_field> fields;
        fields.push_back({"peer", peer_ip});
        fields.push_back({"id", std::to_string(file_id)});
        fields.push_back({"offset", std::to_string(offset)});
        fields.push_back({"length", std::to_string(length)});
        diag().log(diag_level::info, "clipboard.pull.start", std::string(),
                   fields);
      }
      // An image announcement is a snapshot kept with the offer. Serve the
      // bytes directly instead of re-reading the platform clipboard, which
      // may already hold something else by the time the viewer pastes.
      {
        const std::vector<clipboard_offer_entry> offered =
            registry_->clipboard_offer(session->id);
        for (const clipboard_offer_entry& entry : offered) {
          if (entry.id != file_id || entry.image == nullptr) continue;
          const std::vector<uint8_t>& bytes = *entry.image;
          if (offset > bytes.size()) {
            send_clipboard_file_reply(
                file_id, static_cast<uint32_t>(clipboard_pull_status::gone),
                offset, nullptr, 0);
            return;
          }
          const uint64_t take = (std::min)(length, bytes.size() - offset);
          std::vector<diag_field> fields;
          fields.push_back({"id", std::to_string(file_id)});
          fields.push_back({"offset", std::to_string(offset)});
          fields.push_back({"bytes", std::to_string(take)});
          fields.push_back({"ms", std::to_string(now_ms() - pull_started_ms)});
          fields.push_back({"mode", "image"});
          diag().log(diag_level::info, "clipboard.pull.done", std::string(),
                     fields);
          send_clipboard_file_reply(
              file_id, static_cast<uint32_t>(clipboard_pull_status::ok),
              offset, take == 0 ? nullptr : bytes.data() + offset, take);
          return;
        }
      }
      if (!options_.clipboard || !options_.clipboard->available()) {
        send_clipboard_file_reply(
            file_id, static_cast<uint32_t>(clipboard_pull_status::gone),
            offset, nullptr, 0);
        return;
      }
      const uint32_t session_id = session->id;
      std::weak_ptr<session_controller> weak = weak_from_this();
      auto post = options_.post;
      auto registry_ref = registry_;
      std::shared_ptr<clipboard_service> clipboard = options_.clipboard;
      // The clipboard backend calls this on its own thread. A throw there
      // would unwind into a COM/clipboard worker or the event loop and take
      // the whole core down; answer the viewer with a read error instead.
      const auto reply_failure = [weak, file_id, offset]() noexcept {
        try {
          if (auto self = weak.lock()) {
            self->send_clipboard_file_reply(
                file_id, static_cast<uint32_t>(clipboard_pull_status::read_error),
                offset, nullptr, 0);
          }
        } catch (...) {
          // Nothing left to answer with; the log below is the only trace.
        }
      };
      const auto receive_files =
          [weak, post, registry_ref, clipboard, session_id, file_id, offset,
           length, pull_started_ms,
           reply_failure](std::vector<clipboard_file> current) {
        try {
          const std::vector<clipboard_offer_entry> offered =
              registry_ref->clipboard_offer(session_id);
          clipboard_pull_result result = read_clipboard_pull(
              current, offered, file_id, offset, length,
              kClipboardPullChunkBytes);
          if (result.status == clipboard_pull_status::ok && result.stream) {
            // An inner RDP virtual file: the bytes are behind the OLE data
            // object. read_clipboard_pull already validated the id, name and
            // size; the backend reads the range on its worker thread so a
            // blocked RDP channel cannot stall this loop.
            if (file_id == 0 || file_id > current.size()) {
              reply_failure();
              return;
            }
            const clipboard_file target = current[file_id - 1];
            const uint64_t reply_offset = result.offset;
            const uint64_t take = result.length;
            try {
              clipboard->read_file_range(
                  target, reply_offset, take,
                  [weak, post, file_id, pull_started_ms, reply_failure](
                      uint32_t status, uint64_t reply_at,
                      std::vector<uint8_t> data) {
                    try {
                      auto deliver = [weak, file_id, status, reply_at,
                                      pull_started_ms,
                                      data = std::move(data)] {
                        if (auto self = weak.lock()) {
                          std::vector<diag_field> fields;
                          fields.push_back({"id", std::to_string(file_id)});
                          fields.push_back({"status", std::to_string(status)});
                          fields.push_back(
                              {"bytes", std::to_string(data.size())});
                          fields.push_back(
                              {"offset", std::to_string(reply_at)});
                          fields.push_back(
                              {"ms", std::to_string(now_ms() -
                                                    pull_started_ms)});
                          fields.push_back({"mode", "stream"});
                          diag().log(diag_level::info, "clipboard.pull.done",
                                     std::string(), fields);
                          self->send_clipboard_file_reply(
                              file_id, status, reply_at,
                              data.empty() ? nullptr : data.data(),
                              data.size());
                        }
                      };
                      if (post) {
                        post(std::move(deliver));
                      } else {
                        deliver();
                      }
                    } catch (const std::exception& error) {
                      diag().log(diag_level::error, "clipboard.pull.error",
                                 error.what(),
                                 {{"id", std::to_string(file_id)},
                                  {"where", "read_file_range"}});
                      reply_failure();
                    } catch (...) {
                      diag().log(diag_level::error, "clipboard.pull.error",
                                 "unknown exception",
                                 {{"id", std::to_string(file_id)},
                                  {"where", "read_file_range"}});
                      reply_failure();
                    }
                  });
            } catch (const std::exception& error) {
              diag().log(diag_level::error, "clipboard.pull.error",
                         error.what(),
                         {{"id", std::to_string(file_id)},
                          {"where", "read_file_range-start"}});
              reply_failure();
            } catch (...) {
              diag().log(diag_level::error, "clipboard.pull.error",
                         "unknown exception",
                         {{"id", std::to_string(file_id)},
                          {"where", "read_file_range-start"}});
              reply_failure();
            }
            return;
          }
          auto deliver = [weak, file_id, pull_started_ms,
                          result = std::move(result)] {
            if (auto self = weak.lock()) {
              std::vector<diag_field> fields;
              fields.push_back({"id", std::to_string(file_id)});
              fields.push_back(
                  {"status",
                   std::to_string(static_cast<uint32_t>(result.status))});
              fields.push_back(
                  {"bytes", std::to_string(result.data.size())});
              fields.push_back({"offset", std::to_string(result.offset)});
              fields.push_back(
                  {"ms", std::to_string(now_ms() - pull_started_ms)});
              fields.push_back({"mode", result.stream ? "range" : "eager"});
              diag().log(diag_level::info, "clipboard.pull.done",
                         std::string(), fields);
              self->send_clipboard_file_reply(
                  file_id, static_cast<uint32_t>(result.status),
                  result.offset,
                  result.data.empty() ? nullptr : result.data.data(),
                  result.data.size());
            }
          };
          if (post) {
            post(std::move(deliver));
          } else {
            deliver();
          }
        } catch (const std::exception& error) {
          diag().log(diag_level::error, "clipboard.pull.error", error.what(),
                     {{"id", std::to_string(file_id)},
                      {"where", "request_files"}});
          reply_failure();
        } catch (...) {
          diag().log(diag_level::error, "clipboard.pull.error",
                     "unknown exception",
                     {{"id", std::to_string(file_id)},
                      {"where", "request_files"}});
          reply_failure();
        }
      };
      try {
        clipboard->request_files(receive_files);
      } catch (const std::exception& error) {
        diag().log(diag_level::error, "clipboard.pull.error", error.what(),
                   {{"id", std::to_string(file_id)},
                    {"where", "request_files-start"}});
        reply_failure();
      } catch (...) {
        diag().log(diag_level::error, "clipboard.pull.error",
                   "unknown exception",
                   {{"id", std::to_string(file_id)},
                    {"where", "request_files-start"}});
        reply_failure();
      }
      return;
    }
    if (action == "offer") {
      uint64_t size = 0;
      if (const auto it = j.find("size");
          it != j.end() && it->is_number()) {
        size = it->get<uint64_t>();
      }
      // Resume hint: how much the viewer already sent, an optional SHA-256 of
      // that prefix, and an opaque key that keeps two sessions of the same
      // logical upload pointing at one `.part`. Old viewers send none.
      uint64_t offset = 0;
      if (const auto it = j.find("offset");
          it != j.end() && it->is_number_unsigned()) {
        offset = it->get<uint64_t>();
      }
      const std::string digest = string_field(j, "digest");
      const std::string resume = string_field(j, "resume");
      const std::string request = string_field(j, "request");
      // The delayed clipboard path tags the upload it asked for. An ordinary
      // offer carries no tag and the listener ignores it.
      int tag = -1;
      if (const auto it = j.find("clipboard_tag");
          it != j.end() && it->is_number()) {
        tag = it->get<int>();
      }
      // Clipboard files materialised on this host follow the same storage
      // layout as ordinary receives. The viewer's `dest` is a hint from an
      // older build (`~/moLink/clipboard-lazy`) and would ignore a changed
      // root, so it is replaced here rather than trusted.
      std::string destination = string_field(j, "dest");
      if (tag >= 0) {
        std::string root;
        if (options_.auth) {
          root = effective_download_root(options_.auth->settings());
        }
        if (root.empty()) root = default_download_root();
        if (!root.empty()) {
          std::string remote_id =
              session->client_id.empty() ? session->peer_ip
                                         : session->client_id;
          if (remote_id.empty()) remote_id = "unknown";
          const std::string day = download_directory(
              root, remote_id, local_date_string());
          if (!day.empty()) {
            destination =
                path_to_utf8(path_from_utf8(day) / "clipboard");
          }
        }
      }
      diag().log(diag_level::info, "file.offer", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"name", string_field(j, "name")},
                  {"bytes", std::to_string(size)},
                  {"dest", destination},
                  {"offset", std::to_string(offset)}});
      files_->offer(string_field(j, "name"), size, destination, tag, offset,
                    digest, resume, request);
      update_file_retry_timer();
    } else if (action == "clipboard-offer") {
      // The viewer copied files on its own machine. Register the descriptors
      // only; the bytes are fetched when a remote application first pastes.
      if (!options_.lazy || !options_.clipboard ||
          !options_.clipboard->supports_lazy_files()) {
        send_lazy_offer_reply(false, false,
                              "this host cannot render files on demand");
        return;
      }
      std::vector<lazy_clipboard_file> offered;
      const auto files_it = j.find("files");
      if (files_it == j.end() || !files_it->is_array()) {
        send_lazy_offer_reply(false, false, "files must be an array");
        return;
      }
      // Cap the parse before the validator reports the real reason, so a huge
      // array cannot make this loop the expensive part.
      for (const auto& item : *files_it) {
        if (offered.size() >= kMaxLazyFiles) break;
        if (!item.is_object()) {
          send_lazy_offer_reply(false, false,
                                "each file must be an object");
          return;
        }
        lazy_clipboard_file file;
        file.name = string_field(item, "name");
        if (const auto size_it = item.find("size");
            size_it != item.end() && size_it->is_number()) {
          file.size = size_it->get<uint64_t>();
        }
        offered.push_back(std::move(file));
      }
      // `source` posts to this session's event loop; the clipboard thread
      // then waits on its condition variable, never on the network. A viewer
      // that advertised `clipboard_stream` gets a range source, so a paste
      // writes Explorer's target file directly and nothing is staged under
      // ~/moLink. Everyone else keeps the upload-then-CF_HDROP path.
      //
      // A nested RDP session is *not* a reason to materialise the file on
      // this host. mstsc advertises FileGroupDescriptorW/FileContents and
      // answers FILECONTENTS_RANGE, so the virtual stream is the path that
      // reaches the inner desktop without a host-side copy. Forcing the eager
      // source here made every nested copy download in full before the paste
      // could start, and left a half-written staging file when it failed.
      // MOLINK_RDP_STREAM_PUSH=0 is an escape hatch for a real machine whose
      // inner client refuses the stream.
      bool stream = session->clipboard_stream;
      if (stream && options_.clipboard->nested_rdp()) {
        const char* eager = std::getenv("MOLINK_RDP_STREAM_PUSH");
        if (eager != nullptr && std::string(eager) == "0") {
          stream = false;
        }
      }
      std::weak_ptr<session_controller> weak = weak_from_this();
      auto post = options_.post;
      std::shared_ptr<lazy_blob_source> source;
      std::shared_ptr<remote_file_source> new_stream;
      if (stream) {
        new_stream = std::make_shared<remote_file_source>(
            offered, [weak, post](std::size_t index, uint32_t id,
                                  uint64_t offset, uint32_t length) {
              if (weak.expired()) return false;
              auto deliver = [weak, index, id, offset, length] {
                if (auto self = weak.lock()) {
                  self->request_lazy_range(index, id, offset, length);
                }
              };
              if (post) {
                post(std::move(deliver));
              } else {
                deliver();
              }
              return true;
            });
        source = new_stream;
      } else {
        source = std::make_shared<lazy_file_source>(
            offered, [weak, post](std::size_t index) {
              auto deliver = [weak, index] {
                if (auto self = weak.lock()) self->request_lazy_file(index);
              };
              if (post) {
                post(std::move(deliver));
              } else {
                deliver();
              }
            });
      }
      const lazy_offer_error error = options_.lazy->offer(
          session->id, string_field(j, "dest"), offered, source);
      if (error != lazy_offer_error::none) {
        // The previous offer (if any) is still live; leave its routing alone.
        send_lazy_offer_reply(
            false, stream,
            error == lazy_offer_error::too_many_files
                ? "at most 8 files per clipboard offer"
                : (error == lazy_offer_error::too_large
                       ? "clipboard files exceed 2 GiB"
                       : "invalid clipboard file list"));
        return;
      }
      lazy_source_ = std::move(source);
      if (stream) {
        stream_source_ = std::move(new_stream);
      } else {
        stream_source_.reset();
        // Each eager offer owns a tag range; a late upload from the previous
        // offer lands outside this range and is ignored.
        if (lazy_tag_base_ > (1 << 24)) lazy_tag_base_ = 0;
        lazy_tag_base_ += kLazyTagStride;
      }
      std::string install_error;
      if (!options_.clipboard->install_lazy(options_.lazy, install_error)) {
        options_.lazy->clear_session(session->id);
        lazy_source_.reset();
        stream_source_.reset();
        send_lazy_offer_reply(false, stream, install_error);
        return;
      }
      {
        uint64_t total = 0;
        for (const lazy_clipboard_file& file : offered) total += file.size;
        std::vector<diag_field> fields;
        fields.push_back({"peer", peer_ip});
        fields.push_back({"files", std::to_string(offered.size())});
        fields.push_back({"bytes", std::to_string(total)});
        fields.push_back({"dest", string_field(j, "dest")});
        fields.push_back({"mode", stream ? "stream" : "eager"});
        fields.push_back(
            {"nested_rdp",
             options_.clipboard && options_.clipboard->nested_rdp() ? "1"
                                                                   : "0"});
        diag().log(diag_level::info, "clipboard.offer", std::string(), fields);
      }
      send_lazy_offer_reply(true, stream, std::string());
    } else if (action == "clipboard-fetch-failed") {
      // The viewer could not read the local file any more (the clipboard
      // changed). Fail that file at once instead of waiting out the timeout.
      uint64_t index = 0;
      if (const auto it = j.find("index");
          it != j.end() && it->is_number()) {
        index = it->get<uint64_t>();
      }
      diag().log(diag_level::warn, "clipboard.fetch-failed", std::string(),
                 {{"peer", peer_ip}, {"index", std::to_string(index)}});
      if (lazy_source_ && index < lazy_source_->size()) {
        lazy_source_->note_failed(static_cast<std::size_t>(index));
      }
    } else if (action == "mkdir") {
      files_->mkdir(string_field(j, "path"), string_field(j, "dest"));
    } else if (action == "complete") {
      diag().log(diag_level::info, "file.complete", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"id", std::to_string(id)}});
      files_->complete(id);
      update_file_retry_timer();
    } else if (action == "cancel") {
      diag().log(diag_level::info, "file.cancel", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"id", std::to_string(id)}});
      files_->cancel(id);
      update_file_retry_timer();
    } else if (action == "browse") {
      bool roots = false;
      if (const auto it = j.find("roots");
          it != j.end() && it->is_boolean()) {
        roots = it->get<bool>();
      }
      files_->browse(string_field(j, "path"), roots);
    } else if (action == "request") {
      diag().log(diag_level::info, "file.request", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"path", string_field(j, "path")}});
      files_->request(string_field(j, "path"));
      update_file_retry_timer();
    } else if (action == "pull") {
      // Additive: a viewer that reconnected asks for the byte it already
      // saved. An old viewer omits the field and keeps the legacy behaviour.
      std::optional<uint64_t> offset;
      if (const auto it = j.find("offset");
          it != j.end() && it->is_number_unsigned()) {
        offset = it->get<uint64_t>();
      }
      diag().log(diag_level::info, "file.pull", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"id", std::to_string(id)},
                  {"offset", offset ? std::to_string(*offset)
                                    : std::string("-")}});
      if (offset) {
        files_->pull(id, *offset);
      } else {
        files_->pull(id);
      }
      update_file_retry_timer();
    } else if (action == "clipboard-set") {
      // RDP-style paste: put the referenced remote files on the host's
      // clipboard so Explorer can paste them. `image` marks the upload as a
      // PNG that belongs on the image clipboard instead of CF_HDROP.
      std::vector<std::string> requested;
      if (const auto it = j.find("paths");
          it != j.end() && it->is_array()) {
        for (const auto& item : *it) {
          if (item.is_string()) requested.push_back(item.get<std::string>());
        }
      }
      const bool image = bool_field(j, "image", false);
      const std::vector<std::string> resolved = files_->resolve_files(requested);
      bool applied = false;
      std::string failure;
      if (image) {
        // The bytes were uploaded as an ordinary file (the existing chunked
        // channel); read them once and let the native backend publish
        // CF_DIB+PNG / image/png / NSPasteboardTypePNG. The transport file is
        // deleted afterwards: it is a clipboard artifact, not a saved file.
        std::vector<uint8_t> png;
        if (resolved.empty()) {
          failure = "the uploaded image was not found";
        } else {
          std::error_code ec;
          const auto size = std::filesystem::file_size(
              path_from_utf8(resolved.front()), ec);
          if (ec || size == 0 || size > kClipboardImageMaxBytes) {
            failure = "the image is empty or over 8 MiB";
          } else {
            std::ifstream in(path_from_utf8(resolved.front()),
                             std::ios::binary);
            if (in) {
              png.resize(static_cast<std::size_t>(size));
              in.read(reinterpret_cast<char*>(png.data()),
                      static_cast<std::streamsize>(png.size()));
              if (!in) png.clear();
            }
            if (png.empty()) {
              failure = "the image could not be read";
            } else {
              std::string text = string_field(j, "text");
              if (text.size() > 192 * 1024) text.resize(192 * 1024);
              applied = options_.clipboard &&
                        options_.clipboard->available() &&
                        options_.clipboard->set_image(std::move(png),
                                                      std::move(text));
              if (!applied) {
                failure = "the host clipboard does not support images";
              }
            }
          }
          if (options_.clipboard && options_.clipboard->available()) {
            std::error_code remove_ec;
            std::filesystem::remove(path_from_utf8(resolved.front()),
                                    remove_ec);
          }
        }
      } else {
        // These files came from this viewer. Mark them before touching the
        // clipboard so the watcher cannot announce our own reply back to it.
        clipboard_mark_files_written(session->id, resolved);
        applied = options_.clipboard && options_.clipboard->available() &&
                  !resolved.empty() && options_.clipboard->set_files(resolved);
        if (applied) clipboard_note_files_generation(options_.clipboard);
        if (!applied) {
          failure = options_.clipboard && options_.clipboard->available()
                        ? "no valid files to copy"
                        : "the host clipboard does not support file lists";
        }
      }
      diag().log(applied ? diag_level::info : diag_level::warn,
                 "file.clipboard-set", std::string(),
                 {{"peer", peer_ip},
                  {"session_id", session->public_id},
                  {"ok", applied ? "1" : "0"},
                  {"kind", image ? "image" : "files"},
                  {"requested", std::to_string(requested.size())},
                  {"resolved", std::to_string(resolved.size())}});
      uvcpp_json out;
      out["type"] = "file";
      out["action"] = "clipboard";
      out["ok"] = applied;
      out["count"] = applied ? static_cast<int>(resolved.size()) : 0;
      if (!applied) out["message"] = failure;
      send_json(transport.get(), out);
    } else {
      send_error(transport.get(), "bad_file_action",
                 "unknown file action: " + action);
    }
    return;
  }

  if (type == "term-open" || type == "term-attach" || type == "term-resize" ||
      type == "term-close") {
    // The terminal channel on this socket carries the same requests as the
    // standalone `/ws/terminal` endpoint; a page that negotiated `terminal`
    // in hello does not need a second connection (M2 channel reuse).
    if (!require_auth()) return;
    on_terminal_text(type, j);
    return;
  }

  if (type == "bye") {
    close_transport(transport_close::normal, "client said bye");
    return;
  }

  if (type == "input") {
    if (!require_cap(capability::input)) return;
    if (!require_channel(protocol::session_channel::input)) return;
    if (!intent_allows_input(session->intent)) {
      send_error(transport.get(), "intent_mismatch",
                 "a files/chat/terminal session cannot inject input");
      return;
    }
    // A viewer that sent input is the one the user is working in. With no
    // `video-push` foreground signal (legacy clients), this is what makes the
    // clipboard route to the right session.
    const uint64_t input_now = now_ms();
    // The per-move diagnostic splits the viewer's wait into "before the host
    // saw it" and "the host was busy": `recv` is this message's arrival on the
    // wall clock, which is the same clock the diagnostic lines are stamped
    // with. Only collected while the per-event lines are actually written.
    const uint64_t input_recv_ms =
        diag().would_log(diag_level::debug) ? epoch_us() / 1000 : 0;
    session->last_input_ms = input_now;
    session->last_input_event_ms = input_now;
    // Record the arrival for the pipeline diagnostic before doing any work:
    // the gap from this instant to the next grab is what the viewer feels as
    // "the picture waited for me". It is not (yet) a capture request.
    if (options_.capture) options_.capture->note_input(epoch_us());
    if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      const auto events = j.find("events");
      if (events != j.end() && events->is_array()) {
        for (const auto& event : *events) {
          const std::string kind = string_field(event, "k");
          if (kind != "move") {
            std::fprintf(stderr, "host: input k=%s\n", kind.c_str());
          }
        }
      } else {
        const std::string kind = string_field(j, "k");
        if (kind != "move") {
          std::fprintf(stderr, "host: input k=%s\n", kind.c_str());
        }
      }
    }
    if (!options_.input || !options_.input->available()) {
      // The panel answers "did this viewer send anything", so a well-formed
      // event that arrived still counts when this host has injection switched
      // off or no injector: otherwise a host started with --no-input would
      // claim "no input yet" while the viewer is already clicking. Malformed
      // events do not count.
      const auto batch = j.find("events");
      if (batch != j.end() && batch->is_array()) {
        for (const auto& event : *batch) {
          input_event decoded;
          std::string decode_error;
          if (decode_input_event(event, decoded, decode_error)) {
            ++session->input_events;
          }
        }
      } else {
        input_event decoded;
        std::string decode_error;
        if (decode_input_event(j, decoded, decode_error)) {
          ++session->input_events;
        }
      }
      uvcpp_json e;
      e["type"] = "error";
      e["code"] = "not_implemented";
      e["what"] = "input";
      e["message"] = "input injection is unavailable on this host";
      send_json(transport.get(), e);
      return;
    }

    sync_input_rect();
    std::string input_error;
    std::string rejected_error;
    bool rejected = false;
    bool failed = false;
    // A pressed primary button freezes the tile <-> stream decision: a drag
    // must not pay an encoder restart or a full-screen keyframe, and a release
    // keeps the veto for a short settle window. This reuses the existing input
    // channel; no new event stream is introduced.
    //
    // The one exception is the drag itself: `request_stream` below renews a
    // short nudge on every move, which the capture policy honours even while
    // the button is down. A paused drag renews it again on its next move.
    constexpr uint64_t kDragStreamMs = 2000;
    const auto note_pointer = [&](const uvcpp_json& event) {
      if (!options_.capture) return;
      const std::string kind = string_field(event, "k");
      if (kind == "move") {
        // Remember the position so a button event (which carries no
        // coordinates) can report where the drag began and ended.
        number_field(event, "x", session->pointer_x);
        number_field(event, "y", session->pointer_y);
        if (session->pointer_primary_down && !options_.capture->stream_on()) {
          // Issue #177: a drag changes a large part of the screen on every
          // move. Keep the capture on the video stream for this drag instead
          // of sending a fresh full-screen tile block at 10 fps. This is the
          // existing `request_stream` entry point; the capture policy now lets
          // an explicit nudge override its drag veto, while a congested
          // transport still wins.
          //
          // Only nudge when the stream is not already on: `request_stream`
          // also asks for a keyframe, and a drag can deliver over a hundred
          // move events a second. Re-nudging per move would mark every
          // encoded frame a keyframe -- far more expensive than the tiles the
          // drag is trying to avoid. While the stream is live the drag veto
          // already holds it; if a nudge expires mid-drag the next move
          // restarts it once.
          options_.capture->request_stream(kDragStreamMs);
        }
        if (session->pointer_primary_down &&
            diag().would_log(diag_level::debug)) {
          // Per-event only with debug logging on: a drag can be hundreds of
          // moves, and this is the line a synthetic-drag test counts.
          //
          // `recv` (wall clock, same clock as the line stamp) and `lag`
          // (arrival to injection) let the probe split a late move into the
          // part before the host saw it and the part the host itself held:
          // without both, "the wire is slow" and "the host is busy" are the
          // same 40 ms in the report.
          diag().log(diag_level::debug, "input.drag", "drag move",
                     {{"phase", "move"},
                      {"x", coord_field(session->pointer_x)},
                      {"y", coord_field(session->pointer_y)},
                      {"recv", std::to_string(input_recv_ms)},
                      {"lag", std::to_string(now_ms() - input_now)},
                      {"session_id", session->public_id}});
        }
        options_.capture->note_pointer(false, true, now_ms());
        return;
      }
      if (kind == "rel") {
        // A step has no position on the screen, so there is nothing to
        // remember for the drag report and no `input.drag` line to stamp. It
        // is still pointer activity: a drag performed with the pointer captive
        // has to keep the stream on for the same reason a positioned drag
        // does, or the picture freezes exactly while the user is dragging in
        // the 3D scene they asked to be captured.
        if (session->pointer_primary_down && !options_.capture->stream_on()) {
          options_.capture->request_stream(kDragStreamMs);
        }
        options_.capture->note_pointer(false, true, now_ms());
        return;
      }
      if (kind != "button") return;
      double button = 1;
      number_field(event, "button", button);
      if (static_cast<int>(button) != 1) return;
      const bool down = bool_field(event, "down", true);
      session->pointer_primary_down = down;
      // The move and the button travel together from the page, so the
      // position recorded above is the press/release point.
      diag().log(diag_level::info, "input.drag",
                 down ? "drag started" : "drag ended",
                 {{"phase", down ? "start" : "end"},
                  {"x", coord_field(session->pointer_x)},
                  {"y", coord_field(session->pointer_y)},
                  {"session_id", session->public_id}});
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr, "host: input primary button=%s\n",
                     down ? "down" : "up");
      }
      options_.capture->note_pointer(down, false, now_ms());
    };
    // One bad event in a batch must not swallow the key-up after it: a
    // rejected event is logged and the loop continues. A batch may carry 64
    // events, and the one that matters most is `down:false`.
    auto apply = [&](const uvcpp_json& event) {
      input_event decoded;
      std::string decode_error;
      if (!decode_input_event(event, decoded, decode_error)) {
        rejected = true;
        if (rejected_error.empty()) rejected_error = decode_error;
        return false;
      }
      // Counted after decoding, before injection: the panel answers "did this
      // viewer send anything", so an event the host later refuses still counts
      // as arrived. Malformed events do not.
      ++session->input_events;
      const input_injector::status status =
          inject_input_event(*options_.input, decoded, input_error,
                             &send_secure_attention, &wheel_notches_);
      if (status == input_injector::status::rejected) {
        rejected = true;
        if (rejected_error.empty()) {
          rejected_error = input_error.empty() ? "input event was rejected"
                                               : input_error;
        }
      }
      if (status == input_injector::status::unavailable) failed = true;
      if (decoded.type == input_event::kind::key) {
        // A key-up clears ownership even when the injector rejected it: the
        // key is no longer this session's to release. Only an accepted
        // key-down records a hold.
        if (!decoded.down) {
          held_keys_.note(decoded.code, false, now_ms());
        } else if (status == input_injector::status::ok) {
          held_keys_.note(decoded.code, true, now_ms());
        }
      }
      return status != input_injector::status::rejected;
    };
    const auto events = j.find("events");
    if (events != j.end() && events->is_array()) {
      if (events->size() > 64) {
        send_error(transport.get(), "bad_input",
                   "at most 64 events per message");
        return;
      }
      for (const auto& event : *events) {
        if (!apply(event)) continue;
        note_pointer(event);
      }
    } else if (apply(j)) {
      note_pointer(j);
    }
    if (rejected) {
      const std::string& message =
          rejected_error.empty() ? input_error : rejected_error;
      diag().log(diag_level::warn, "input.rejected",
                 message.empty() ? "input event was rejected" : message,
                 {{"peer", peer_ip}});
      // Injection failures used to leave this empty, so the page could only
      // show the raw `bad_input` code. The injector now names the value, but
      // keep a last-resort message for an older or future backend.
      send_error(transport.get(), "bad_input",
                 message.empty() ? "input event was rejected" : message);
    } else if (failed) {
      // SendInput fails silently on the secure desktop and for elevated
      // windows; tell the client instead of dropping every event without a
      // word. Rate-limit it so a moving pointer cannot flood the socket.
      const std::uint64_t now = now_ms();
      if (now - last_input_error_ms_ >= 5000) {
        last_input_error_ms_ = now;
        diag().log(diag_level::warn, "input.unavailable",
                   "the host could not inject input", {{"peer", peer_ip}});
        send_error(transport.get(), "input_unavailable",
                   "the host could not inject input");
      }
    }
    return;
  }

  if (type == "client-log") {
    // The page has no console of its own; the local core's proxy prints what
    // it tunnels here. Accept it quietly -- it used to come back to the client
    // as "unsupported control type".
    if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
      std::fprintf(stderr, "host: client-log %s\n",
                   string_field(j, "text").c_str());
    }
    return;
  }

  send_error(transport.get(), "unknown_type",
             "unsupported control type: " + type);
}

void session_controller::on_binary(const uint8_t* data, std::size_t len) {
  std::shared_ptr<session_transport> transport = transport_;
  std::shared_ptr<session_info> session = session_.lock();
  if (!transport || !session) return;

  session->last_seen_ms = now_ms();
  if (options_.lock) {
    options_.lock->touch(!is_loopback_peer(transport->peer_ip()));
  }
  constexpr std::size_t kUnauthenticatedPacketBytes = 128u * 1024u;
  if (!session->authenticated &&
      len > kUnauthenticatedPacketBytes) {
    diag().log(diag_level::warn, "session.reject",
               "unauthenticated packet too large",
               {{"reason", "message_too_large"},
                {"peer", transport->peer_ip()},
                {"bytes", std::to_string(len)}});
    send_error(transport.get(), "message_too_large",
               "packets from an unauthenticated connection are limited to "
               "128 KiB");
    close_transport(transport_close::policy, "packet too large");
    return;
  }
  protocol::packet pkt;
  std::string err;
  if (!protocol::decode_packet(data, len, pkt, err)) {
    send_error(transport.get(), "bad_packet", err);
    return;
  }
  switch (static_cast<protocol::packet_type>(pkt.type)) {
    case protocol::packet_type::ping: {
      protocol::packet pong;
      pong.type = static_cast<uint8_t>(protocol::packet_type::pong);
      pong.session = pkt.session;
      pong.seq = pkt.seq;
      pong.ts_us = epoch_us();
      std::vector<uint8_t> out;
      if (protocol::encode_packet(pong, out, err)) {
        transport->send_binary(transport_channel::control, out.data(),
                               out.size());
      }
      break;
    }
    case protocol::packet_type::voice: {
      if (!session->authenticated || !voice_active_ || !options_.voice) break;
      if (!registry_->has_capability(session->id, capability::audio)) {
        send_forbidden(transport.get(), capability::audio);
        break;
      }
      options_.voice->play(pkt.payload.data(), pkt.payload.size());
      break;
    }
    case protocol::packet_type::forward_data: {
      if (!session->authenticated) {
        send_error(transport.get(), "unauthorized",
                   "send a hello message with a valid token");
        break;
      }
      uint16_t stream = 0;
      const uint8_t* payload = nullptr;
      std::size_t payload_len = 0;
      if (!decode_port_forward_payload(pkt.payload.data(), pkt.payload.size(),
                                       stream, payload, payload_len)) {
        send_error(transport.get(), "bad_packet",
                   "forward data frame is truncated");
        break;
      }
      if (forward_host_) {
        forward_host_->on_data(stream, payload, payload_len);
      }
      break;
    }
    case protocol::packet_type::file_data: {
      if (!session->authenticated || !files_) {
        send_error(transport.get(), "unauthorized",
                   "send a hello message with a valid token");
        break;
      }
      if (!protocol::channel_enabled(session->channels,
                                    protocol::session_channel::files)) {
        send_error(transport.get(), "channel_off",
                   "this session did not negotiate the files channel");
        diag().log(diag_level::warn, "file.channel.error",
                   "file chunk arrived without the files channel",
                   {{"peer", transport->peer_ip()},
                    {"bytes", std::to_string(len)}});
        break;
      }
      if (!registry_->has_capability(session->id, capability::files_write)) {
        send_forbidden(transport.get(), capability::files_write);
        break;
      }
      if (pkt.payload.size() < 16) {
        send_error(transport.get(), "bad_packet",
                   "file chunk header is truncated");
        break;
      }
      uint32_t id = 0;
      uint64_t offset = 0;
      std::memcpy(&id, pkt.payload.data(), sizeof(id));
      std::memcpy(&offset, pkt.payload.data() + 8, sizeof(offset));
      files_->chunk(id, offset, pkt.payload.data() + 16,
                    pkt.payload.size() - 16);
      break;
    }
    case protocol::packet_type::clipboard_range: {
      // Reply to a virtual-file `fetch`: u32 request id, u32 error code,
      // u64 offset, then the bytes. An error code makes the waiting Read()
      // fail at once instead of sitting until its timeout.
      if (!session->authenticated) {
        send_error(transport.get(), "unauthorized",
                   "send a hello message with a valid token");
        break;
      }
      if (!registry_->has_capability(session->id, capability::files_read)) {
        send_forbidden(transport.get(), capability::files_read);
        break;
      }
      if (pkt.payload.size() < 16) {
        send_error(transport.get(), "bad_packet",
                   "clipboard range header is truncated");
        break;
      }
      uint32_t id = 0;
      uint32_t code = 0;
      uint64_t offset = 0;
      std::memcpy(&id, pkt.payload.data(), sizeof(id));
      std::memcpy(&code, pkt.payload.data() + 4, sizeof(code));
      std::memcpy(&offset, pkt.payload.data() + 8, sizeof(offset));
      try {
        if (stream_source_) {
          stream_source_->note_range(id, code, offset,
                                     pkt.payload.data() + 16,
                                     pkt.payload.size() - 16);
        }
      } catch (const std::exception& error) {
        // A malformed/oversized reply must fail the waiting paste, not
        // terminate the event loop.
        diag().log(diag_level::error, "clipboard.pull.error", error.what(),
                   {{"where", "note_range"}});
        try {
          if (stream_source_) {
            stream_source_->note_range(id, 2, offset, nullptr, 0);
          }
        } catch (...) {
        }
      } catch (...) {
        diag().log(diag_level::error, "clipboard.pull.error",
                   "unknown exception", {{"where", "note_range"}});
        try {
          if (stream_source_) {
            stream_source_->note_range(id, 2, offset, nullptr, 0);
          }
        } catch (...) {
        }
      }
      break;
    }
    case protocol::packet_type::terminal_data: {
      // Keyboard/paste bytes for one terminal. Only input frames are accepted
      // here: an output frame arriving from a viewer would be a peer typing
      // into its own screen, and accepting it would let a viewer forge the
      // byte stream a second viewer is watching.
      if (!session->authenticated || !options_.terminal ||
          terminal_viewer_ == 0) {
        send_error(transport.get(), "unauthorized",
                   "send a hello message with a valid token");
        break;
      }
      if (!terminal_channel_open() ||
          !protocol::channel_enabled(session->channels,
                                     protocol::session_channel::terminal)) {
        send_error(transport.get(), "terminal_disabled",
                   "this session has no terminal channel");
        break;
      }
      protocol::terminal_body body;
      if (!protocol::decode_terminal_body(pkt.payload.data(),
                                          pkt.payload.size(), body)) {
        send_error(transport.get(), "bad_packet",
                   "terminal frame is truncated or names no terminal");
        break;
      }
      if (body.kind != protocol::kTerminalInput) {
        send_error(transport.get(), "bad_packet",
                   "terminal output frames are host to viewer only");
        break;
      }
      if (terminal_attached_.count(body.id) == 0) {
        send_error(transport.get(), "term_not_found",
                   "terminal is not open");
        break;
      }
      options_.terminal->write(body.id, body.data, body.len);
      break;
    }
    case protocol::packet_type::input:
      send_error(transport.get(), "not_implemented",
                 "input injection is not implemented");
      break;
    default:
      send_error(transport.get(), "unexpected_packet",
                 "packet type not accepted here");
      break;
  }
}

void session_controller::kick() {
  if (finished_) return;
  close_transport(transport_close::policy, "kicked by host");
}

void session_controller::on_close(int code, const std::string& reason) {
  // The transport itself is ending this session (peer close, read error,
  // protocol error). Tear the session down; the owning `transport_` reference
  // is released when this controller is destroyed, which is after the
  // transport's callback returns.
  finish_close(code, reason);
}

void session_controller::close_transport(int code, const std::string& reason) {
  // This side is ending the session. libuvcpp does **not** invoke on_close for
  // a locally initiated close, so the push clock must be stopped here, before
  // the connection can be recycled.
  std::shared_ptr<session_info> session = session_.lock();
  if (session) session->push_enabled = false;
  // Keep the owning reference for the rest of this controller's life instead
  // of resetting it here: transport_ is read by callbacks that can run on the
  // clipboard/audio threads, and a concurrent reset would race on the
  // shared_ptr itself. The transport is already latched closed, so every send
  // is a no-op. The controller owns the object until teardown completes.
  if (transport_) transport_->close(code, reason);
  // A local close has no callback coming, so run the teardown now. If the
  // transport does report one anyway, finish_close() is idempotent.
  finish_close(code, reason);
  // Only now is it safe to clear the record's weak view: finish_close() took
  // it out of the registry, so a supervisor snapshot can no longer be copying
  // this weak_ptr while we reset it.
  if (session) session->transport.reset();
}

void session_controller::finish_close(int code, const std::string& reason) {
  if (finished_) return;
  finished_ = true;
  std::shared_ptr<session_info> session = session_.lock();
  if (!session) return;
  {
    const uint64_t now = now_ms();
    const uint64_t duration =
        session->connected_ms != 0 && now > session->connected_ms
            ? now - session->connected_ms
            : 0;
    std::vector<diag_field> fields;
    fields.push_back({"peer", session->peer_ip});
    fields.push_back({"session_id", session->public_id});
    fields.push_back({"close_code", std::to_string(code)});
    if (!reason.empty()) fields.push_back({"reason", reason});
    fields.push_back({"ms", std::to_string(duration)});
    fields.push_back({"auth", session->authenticated ? "1" : "0"});
    diag().log(diag_level::info, "session.close", std::string(), fields);
    // Only an authenticated visit is worth a phone notification: a refused
    // hello is reported by the auth_failed event, and an unauthenticated
    // connection that simply went away was never a session.
    if (options_.events && session->authenticated) {
      notify::session_event event;
      event.type = notify::session_event::kind::closed;
      event.peer_ip = session->peer_ip;
      event.client = session->client_name;
      event.duration_ms = duration;
      event.reason = reason.empty() ? "peer closed" : reason;
      if (code != 0) {
        event.reason += " (" + std::to_string(code) + ")";
      }
      options_.events->publish(std::move(event));
    }
  }
  if (chat_subscription_ != 0 && options_.chat) {
    options_.chat->unsubscribe(chat_subscription_);
    chat_subscription_ = 0;
  }
  if (audio_subscription_ != 0 && options_.audio) {
    options_.audio->unsubscribe(audio_subscription_);
    audio_subscription_ = 0;
  }
  if (call_subscription_ != 0 && options_.call) {
    options_.call->unsubscribe(call_subscription_);
    call_subscription_ = 0;
  }
  if (options_.call) options_.call->hangup(session->id);
  stop_voice();
  // Detach the terminal listener before the transport disappears; a viewer
  // that drops reclaims the terminals it opened, exactly like `/ws/terminal`.
  stop_terminal_channel();
  if (file_retry_timer_) file_retry_timer_->stop();
  // Wake any clipboard thread blocked on this session's lazy offer before the
  // transport goes away, then release the host clipboard if we owned it.
  stream_source_.reset();
  lazy_source_.reset();
  if (options_.lazy && options_.lazy->clear_session(session->id) &&
      options_.clipboard) {
    options_.clipboard->uninstall_lazy();
  }
  if (files_) files_->close_all();
  if (forward_host_) {
    forward_host_->stop();
    forward_host_.reset();
  }
  if (session->access_request_id != 0 && options_.access_requests) {
    options_.access_requests->remove(session->access_request_id);
  }
  registry_->remove(session->id);
  g_clipboard_echoes.forget_session(session->id);
  // This is the moment a viewer is most likely to reconnect. Open the fast
  // pending-poll window so the host notices the returning connect_id in a
  // quarter of the idle interval instead of waiting out the current second.
  if (options_.poll_pace) options_.poll_pace->note_session_closed(now_ms());
  // Stop grabbing the screen once nobody is watching.
  if (options_.capture && !registry_->has_authenticated()) {
    options_.capture->set_active(false);
  }
  // A dropped connection must not leave a key down. Release only the keys
  // this session pressed: another authenticated viewer may still be holding
  // the same modifier, and a global release_all() would take it away from
  // them. With no viewers left, release everything (buttons included).
  if (options_.input) {
    if (!registry_->has_authenticated()) {
      options_.input->release_all();
      held_keys_.clear();
    } else {
      const std::vector<input_event> released = held_keys_.release_all();
      for (const input_event& event : released) {
        options_.input->key(event.code, false);
      }
      if (!released.empty()) {
        diag().log(diag_level::info, "input.release",
                   "session close released held keys",
                   {{"peer", session->peer_ip},
                    {"keys", std::to_string(released.size())}});
      }
    }
  }
  if (held_scan_timer_) {
    held_scan_timer_->stop();
    held_scan_timer_.reset();
  }
  (void)code;
  (void)reason;
}

uvcpp::uvcpp_web_ws_handler make_ws_handler(
    std::shared_ptr<session_registry> registry, session_options options) {
  return [registry, options](uvcpp::uvcpp_web_ws_request& ws) {
    uvcpp::uvcpp_ws_connection* conn = ws.connection();
    if (conn == nullptr) return;

    // Control messages are small JSON documents; the bulk data travels in the
    // other direction as binary packets.
    conn->set_max_message_size(1024u * 1024u);

    auto transport = std::make_shared<ws_transport>(
        conn, ws.request().peer_ip(), ws.request().peer_port());
    auto controller =
        std::make_shared<session_controller>(registry, transport, options);
    const std::string* token = ws.query("token");
    controller->start(token);
  };
}

session_supervisor::session_supervisor(
    uvcpp::uvcpp_web_app& app, std::shared_ptr<session_registry> registry,
    session_options options)
    : app_(app), registry_(std::move(registry)), options_(std::move(options)) {}

session_supervisor::~session_supervisor() { stop(); }

void session_supervisor::start() {
  if (running_.exchange(true)) return;
  // Push what the host user copies to every viewer, the way RDP redirects the
  // clipboard in both directions. The page already pushes its own clipboard
  // here (clipboard-sync), so this closes the return path: text copied inside
  // the remote desktop -- by an application, or by an RDP client with its own
  // clipboard redirection -- reaches the viewer's clipboard without a click.
  if (options_.clipboard) {
    const std::shared_ptr<session_registry> registry = registry_;
    const auto post = options_.post;
    const std::string device = options_.device_id;
    const std::shared_ptr<auth_state> auth = options_.auth;
    options_.clipboard->watch(
        [registry, post, device, auth,
         clipboard = options_.clipboard](std::string text,
                                         clipboard_owner owner) {
          log_clipboard_owner(owner, "in");
          if (owner == clipboard_owner::self) return;
          if (text.empty() || text.size() > 192 * 1024) return;
          // The clipboard is text now; a later copy of the same file list is
          // a new action and must be announced again.
          clipboard_reset_files_signature();
          const std::string hash = clipboard_hash(text);
          const std::string key = clipboard_text_key(hash, text.size());
          // Only our own immediate write is suppressed here. A second copy of
          // the same text is a new clipboard event and must reach the viewer,
          // so the content hash is never a "nothing changed" test. The one
          // exception is a copy the periodic poll already announced a moment
          // ago: this callback is that same copy, noticed twice.
          if (clipboard_take_local_write_echo(key)) {
            diag().log(diag_level::debug, "clipboard.announce", std::string(),
                       {{"direction", "echo"}, {"kind", "text"}});
            return;
          }
          const uint64_t generation =
              clipboard != nullptr ? clipboard->content_generation() : 0;
          if (!clipboard_claim_host_copy(key, /*watch=*/true, generation)) {
            diag().log(diag_level::debug, "clipboard.announce", std::string(),
                       {{"direction", "same-copy"},
                        {"kind", "text"},
                        {"source", "watch"}});
            return;
          }
          publish_host_text(registry, post, clipboard, text, hash, key, device,
                            auth);
        });
    // Files copied on the host (Explorer Ctrl+C) are announced to the active
    // viewer as session-scoped ids, plus the legacy path list for the files
    // panel. Publish only on a real change; the per-session echo table also
    // stops a list this machine just materialised for a viewer from echoing
    // back, while leaving another active viewer eligible.
    const std::shared_ptr<clipboard_service> clipboard = options_.clipboard;
    options_.clipboard->watch_files(
        [registry, post, clipboard, auth](std::vector<clipboard_file> files,
                                          clipboard_owner owner) {
          log_clipboard_owner(owner, "in");
          if (owner == clipboard_owner::self) return;
          if (files.empty()) return;
          publish_clipboard_files(registry, post, std::move(files),
                                  clipboard && clipboard->nested_rdp(),
                                  clipboard_allow_broadcast(auth),
                                  clipboard ? clipboard->content_generation()
                                            : 0);
        });
    // Images copied on the host (a screenshot, or a picture in a document)
    // travel as one virtual file over the existing pull channel. The same
    // copy's text is carried in the message when it has one, so the viewer can
    // write both formats instead of the later one clearing the earlier one.
    options_.clipboard->watch_images(
        [registry, post, clipboard, auth,
         device](clipboard_image image, clipboard_owner owner) {
          log_clipboard_owner(owner, "in");
          switch (clipboard_image_disposition_for(owner, image)) {
            case clipboard_image_disposition::drop_self:
            case clipboard_image_disposition::drop_empty:
              return;
            case clipboard_image_disposition::drop_too_large:
              diag().log(diag_level::warn, "clipboard.image", std::string(),
                         {{"too_large", "1"},
                          {"bytes", std::to_string(image.source_bytes)}});
              return;
            case clipboard_image_disposition::announce:
              break;
          }
          std::string text;
          if (clipboard) {
            // The picture and the text are one copy; the message below carries
            // both so the receiver does not end up with only one of them.
            text = read_clipboard_text_blocking(*clipboard,
                                                std::chrono::milliseconds(1500));
          }
          if (text.size() > 192 * 1024) text.clear();
          auto png = std::make_shared<const std::vector<uint8_t>>(
              std::move(image.png));
          const uint64_t generation =
              clipboard ? clipboard->content_generation() : 0;
          publish_clipboard_image(registry, post, std::move(png),
                                  std::move(text), device, auth,
                                  clipboard && clipboard->nested_rdp(),
                                  generation);
        });
  }
  thread_ = std::thread([this] { run(); });
  if (options_.post && options_.capture) {
    push_thread_ = std::thread([this] { run_push_clock(); });
  }
}

void session_supervisor::stop() {
  if (!running_.exchange(false)) return;
  if (thread_.joinable()) thread_.join();
  if (push_thread_.joinable()) push_thread_.join();
}

/// Whether a CPU-only host measured AV1 fast enough to seed the auto codec
/// ladder at the current screen size and capture rate.
///
/// The sample is taken once per screen shape by @ref capture_base, so a
/// caller may ask on every supervisor tick: only the first ask after a size
/// change (or after a rejected sample went stale) pays the measurement.
bool session_supervisor::av1_cpu_fast() {
  if (options_.capture == nullptr) return false;
  // The measurement is about the screen the stream will actually carry, so it
  // is keyed by that screen's size: switching to a 4K monitor re-measures
  // instead of trusting a number taken at 1080p.
  int width = 0;
  int height = 0;
  if (const auto frame = options_.capture->latest()) {
    width = frame->width;
    height = frame->height;
  }
  if (width <= 0 || height <= 0) {
    const display_info info = options_.capture->current_display_info();
    width = info.width;
    height = info.height;
  }
  if (width <= 0 || height <= 0) return false;  // no shape to time yet

  // Field diagnosis: MOLINK_AV1_CPU=0 keeps CPU AV1 out of the auto rung even
  // on a machine that measures fast, =1 accepts it without measuring (a host
  // whose AV1 encoder is elsewhere, e.g. a GPU driver NVENC does not name).
  const char* forced = std::getenv("MOLINK_AV1_CPU");
  if (forced != nullptr && std::strcmp(forced, "0") == 0) return false;
  if (forced != nullptr && std::strcmp(forced, "1") == 0) return true;

  const std::string key = std::to_string(width) + "x" + std::to_string(height);
  const uint64_t now_ms = static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
  const int target_fps = options_.capture->target_fps();
  // A rejected sample is retried after five minutes: a machine that was busy
  // while it was timed looks slow, and that must not keep AV1 off for the
  // whole session. An accepted one is kept for the shape.
  constexpr uint64_t kRetryMs = 5 * 60 * 1000;
  if (key != av1_speed_key_ ||
      (now_ms - av1_speed_at_ms_ >= kRetryMs &&
       !av1_cpu_fast_enough(av1_speed_, target_fps))) {
    av1_speed_key_ = key;
    av1_speed_ = options_.capture->measure_av1_speed(width, height);
    av1_speed_at_ms_ = now_ms;
    diag().log(diag_level::info, "video.encoder", "cpu av1 gate",
               {{"size", key},
                {"measured", av1_speed_.measured ? "yes" : "no"},
                {"ms", std::to_string(av1_speed_.median_ms)},
                {"target_fps", std::to_string(target_fps)},
                {"fast", av1_cpu_fast_enough(av1_speed_, target_fps) ? "yes"
                                                                    : "no"}});
  }
  return av1_cpu_fast_enough(av1_speed_, target_fps);
}

/// Counters shared between the clock thread and the lambda it posts. A due
/// tick that produced no picture is otherwise invisible: the capture keeps
/// producing, the queue keeps growing, and only a probe attached to a viewer
/// can tell what is missing. These counters let the clock name the reason.
struct push_clock_tally {
  std::atomic<uint64_t> due{0};
  std::atomic<uint64_t> posted{0};
  std::atomic<uint64_t> ran{0};
  std::atomic<uint64_t> held{0};
  std::atomic<uint64_t> sent{0};
  std::atomic<uint64_t> declined{0};
};

/// The host side of the frame clock (Phase 2 of the media transport rebuild).
///
/// Every tick offers each push session the newest capture; frames the viewer
/// never got to are never sent, so a slow link does not build a backlog of
/// obsolete deltas. The rate follows the capture target and is halved while a
/// viewer reports that it cannot paint what it already receives -- the same
/// feedback the pull path uses to lower detail, applied to cadence instead.
void session_supervisor::run_push_clock() {
  video_push_clock clock(options_.capture ? options_.capture->target_fps()
                                          : video_push_clock::kDefaultFps);
  auto tally = std::make_shared<push_clock_tally>();
  // Input priority: for this long after an input event the sender follows the
  // capture cadence instead of the (possibly 5 fps) target. The capture has
  // already skipped its own wait; holding the finished frame for the next slow
  // tick would move the stall into the send queue.
  constexpr uint64_t kInputActiveWindowUs = 500000;
  while (running_.load()) {
    // A short slice (never longer than 10 ms) lets a newly arrived input
    // promote the next send without waiting out a 5 fps interval. Outside an
    // interaction the clock still fires only on its own boundary below.
    std::this_thread::sleep_for(std::chrono::milliseconds(
        (std::min)(clock.interval_ms(), static_cast<uint64_t>(10))));
    if (!running_.load()) break;
    if (!registry_->has_authenticated() || !options_.capture) continue;
    const uint64_t last_input = options_.capture->last_input_us();
    const uint64_t active_now_us = epoch_us();
    const bool input_active =
        last_input != 0 && active_now_us > last_input &&
        active_now_us - last_input < kInputActiveWindowUs;
    // The requested rate, for tiles and the stream alike: a viewer that
    // cannot keep up lowers it through note_viewer() below.
    clock.set_target_fps(options_.capture->target_fps());
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    // Always advance the clock, but a recent input may also send between
    // ticks: the newest capture is already waiting in the history.
    const bool due = clock.due(now_ms);
    if (!due && !input_active) continue;
    tally->due.fetch_add(1, std::memory_order_relaxed);

    // Read the viewer feedback here rather than inside the posted lambda: the
    // supervisor must not capture `this`, a post can outlive stop().
    double slowest = 0.0;
    bool dropping = false;
    bool any = false;
    int viewers = 0;
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated || !peer.push_enabled ||
          peer.transport.expired()) {
        continue;
      }
      if (!intent_wants_video(peer.intent)) continue;
      any = true;
      ++viewers;
      if (peer.viewer_stats_ms == 0 || now_ms - peer.viewer_stats_ms > 3000) {
        continue;
      }
      const double fps = peer.viewer_paint_fps;
      if (fps <= 0.0) continue;
      slowest = slowest <= 0.0 ? fps : std::min(slowest, fps);
      if (peer.viewer_dropped > 0) dropping = true;
    }
    if (!any) continue;
    if (slowest <= 0.0) {
      // Nobody reported a paint rate: the clock may still be carrying a rate
      // from a viewer that has gone. Release it instead of serving the next
      // viewer at that cadence (issue #512).
      clock.note_no_viewer(now_ms);
    } else {
      clock.note_viewer(slowest, dropping ? 1 : 0, now_ms);
    }

    // Unacknowledged pictures, from the per-frame acknowledgements. The count
    // is the pictures really sent and not yet painted (issue #509);
    // `last_capture_seq` minus the acked sequence is a distance in the capture
    // stream, not a queue length. This is reported here and used by the send
    // loop, which skips a viewer already holding a full window. The clock
    // itself is not lowered by it: a full window is the normal state of a
    // flow-controlled sender, and halving the rate whenever the queue reached
    // the window pinned the whole clock at the floor (a 4 fps viewer received
    // 0.9 fps in the acceptance run). An acknowledgement older than
    // kViewerAckStaleMs stops counting -- a viewer that closed its lid or
    // stopped painting must not hold its own video off.
    // The window is per viewer (issue #512): one painting once a second may
    // hold a single picture, a 30 fps viewer the full three. The log names the
    // viewer furthest past its own window, so a held send can be explained
    // without a probe attached.
    int worst_inflight = -1;
    int worst_window = video_push_clock::kAckWindowFrames;
    int worst_over = 0;
    uint64_t worst_ack_age_ms = 0;
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated || !peer.push_enabled || !peer.frame_ack) {
        continue;
      }
      if (!intent_wants_video(peer.intent)) continue;
      if (peer.viewer_ack_seq < 0) continue;
      if (peer.viewer_ack_ms == 0 || now_ms < peer.viewer_ack_ms ||
          now_ms - peer.viewer_ack_ms > kViewerAckStaleMs) {
        continue;
      }
      const int frames = peer.unpainted_sent_frames < 0
                             ? 0
                             : peer.unpainted_sent_frames;
      const uint64_t ack_age = now_ms >= peer.viewer_ack_ms
                                   ? now_ms - peer.viewer_ack_ms
                                   : 0;
      if (ack_age > worst_ack_age_ms) worst_ack_age_ms = ack_age;
      const int window = viewer_ack_window(peer.viewer_ack_interval_ms,
                                           video_push_clock::kAckWindowFrames);
      const int over = frames - window;
      if (worst_inflight < 0 || over > worst_over) {
        worst_inflight = frames;
        worst_window = window;
        worst_over = over;
      }
    }
    if (worst_inflight >= 0 && worst_over >= 0 &&
        (last_video_ack_log_ms_ == 0 ||
         now_ms - last_video_ack_log_ms_ >= 2000)) {
      last_video_ack_log_ms_ = now_ms;
      diag().log(diag_level::info, "video.ack",
                 "holding sends for unpainted frames",
                 {{"inflight", std::to_string(worst_inflight)},
                  {"window", std::to_string(worst_window)},
                  {"fps", std::to_string(clock.fps())}});
    }

    // Tile backpressure (issue #177): a queue that is already holding frames,
    // or a single send-side deflate that overran its frame budget, halves the
    // tile cadence (10 -> 5 fps). Only tile frames count: a stream frame has
    // no tile payload and its encoder has its own budget. The clock leaves the
    // reduced rate only after kPressureRecoverMs without pressure, so a queue
    // hovering at the threshold does not make the picture flap.
    const uint64_t frame_budget_us =
        options_.capture->target_fps() > 0
            ? 1000000ull / static_cast<uint64_t>(options_.capture->target_fps())
            : 0;
    constexpr std::size_t kTileBacklogBytes = 512 * 1024;
    bool tile_pressured = false;
    for (const session_info& peer : registry_->snapshot()) {
      if (!peer.authenticated || !peer.push_enabled ||
          peer.transport.expired() || !peer.tile_state) {
        continue;
      }
      if (!peer.tile_state->last_tiles.load()) continue;
      const std::shared_ptr<session_transport> transport =
          peer.transport.lock();
      if (transport &&
          transport->video_backlog_bytes() > kTileBacklogBytes) {
        tile_pressured = true;
      }
      const uint64_t encode_us = peer.tile_state->encode_us.load();
      if (frame_budget_us != 0 && encode_us > frame_budget_us) {
        tile_pressured = true;
      }
    }
    clock.note_backpressure(tile_pressured, now_ms);

    auto registry_ref = registry_;
    auto post = options_.post;
    session_options options = options_;
    tally->posted.fetch_add(1, std::memory_order_relaxed);
    post([registry_ref, options, now_ms, tally] {
      tally->ran.fetch_add(1, std::memory_order_relaxed);
      for (const session_info& peer : registry_ref->snapshot()) {
        if (!peer.authenticated || !peer.push_enabled ||
            peer.transport.expired()) {
          continue;
        }
        if (!intent_wants_video(peer.intent)) continue;
        const std::shared_ptr<session_info> live = registry_ref->find(peer.id);
        if (!live) continue;
        // Hold the transport for this whole tick: the record carries a weak
        // view, and a close that raced the snapshot must not leave a dangling
        // pointer for the frame send. send_frame_payload() re-checks the weak
        // reference too, so a teardown between here and the send still skips.
        const std::shared_ptr<session_transport> transport =
            live->transport.lock();
        if (!transport) continue;
        // A viewer still holding a full window of unpainted pictures is passed
        // over this tick. The clock lowers its rate for a slow viewer, but a
        // rate is not a queue bound: at the floor it still adds a picture per
        // interval, and a 1 fps viewer stayed three to five pictures behind
        // (issue #509). Only the send loop can stop adding to a queue the
        // viewer cannot drain. The rule expires with the acknowledgement, so a
        // viewer that stops acking gets its pictures again after
        // kViewerAckStaleMs instead of a frozen screen.
        //
        // Before the first acknowledgement there is no cadence to measure, but
        // there is a queue: a viewer that paints once a second was handed the
        // whole capture backlog while its first ack was in flight (30 pictures
        // in the first second of an 18 s run). The first send is the reference
        // for that grace window; a viewer that never acknowledges falls back to
        // the old behaviour after kViewerAckStaleMs.
        // A viewer that sends no frame acknowledgements is measured with the
        // queue probe instead: while a probe has been waiting longer than the
        // viewer's base latency plus the allowance, the next picture is held
        // back. That drains the receiver's socket buffer -- already
        // acknowledged, so no sender-side byte count sees it -- and keeps a
        // file chunk from sitting behind megabytes of video.
        if (!live->frame_ack) {
          maybe_send_link_probe(transport.get(), *live, now_ms);
          if (link_probe_holds_video(live->link_probe_ms,
                                     live->link_probe_answered,
                                     live->link_probe_base_ms, now_ms)) {
            tally->held.fetch_add(1, std::memory_order_relaxed);
            continue;
          }
        }
        uint64_t ack_ref_ms = viewer_window_reference_ms(
            live->viewer_ack_ms, live->viewer_first_send_ms,
            live->unpainted_sent_frames);
        // Until the viewer's cadence is measured (two acks) one picture is
        // enough: three startup pictures were still half a second of queue for
        // a viewer painting once a second, and the second ack -- which is what
        // measures the cadence -- comes right after the second picture.
        const int window =
            live->viewer_ack_interval_ms == 0
                ? 1
                : viewer_ack_window(live->viewer_ack_interval_ms,
                                    video_push_clock::kAckWindowFrames);
        if (viewer_window_holds_send(live->unpainted_sent_frames,
                                     live->frame_ack, ack_ref_ms, now_ms,
                                     kViewerAckStaleMs, window)) {
          tally->held.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        if (live->viewer_first_send_ms == 0) live->viewer_first_send_ms = now_ms;
        const int64_t seq_before = live->last_capture_seq;
        send_capture_frame(transport.get(), live, options, /*push=*/true);
        if (live->last_capture_seq != seq_before) {
          tally->sent.fetch_add(1, std::memory_order_relaxed);
        } else {
          tally->declined.fetch_add(1, std::memory_order_relaxed);
        }
        // These rode along with `request-frame` in the pull model. A pushed
        // session sends no requests, so the clock has to carry them or the
        // cursor freezes and the sequence map that names stale cells never
        // reaches the viewer.
        maybe_send_cursor(transport.get(), live, options);
        send_tile_seq(transport.get(), live, options);
      }
    });

    // A due tick that produced no picture used to be silent: the capture kept
    // publishing, the queue grew, and from the outside the stream simply
    // stopped. Report it once every two seconds with the counters that say
    // where the picture stopped -- held by the acknowledgement window, a post
    // that never ran, or a send that found nothing new (a keyframe wait is one
    // such decline; `video.push.wait` names it in that case).
    const uint64_t sent_now = tally->sent.load(std::memory_order_relaxed);
    const uint64_t due_now = tally->due.load(std::memory_order_relaxed);
    const uint64_t posted_now = tally->posted.load(std::memory_order_relaxed);
    const uint64_t ran_now = tally->ran.load(std::memory_order_relaxed);
    if (push_tally_ms_ == 0) {
      push_tally_ms_ = now_ms;
      push_tally_due_ = due_now;
      push_tally_posted_ = posted_now;
      push_tally_ran_ = ran_now;
      push_tally_sent_ = sent_now;
    } else if (now_ms >= push_tally_ms_ + 2000) {
      const uint64_t due_delta = due_now - push_tally_due_;
      const uint64_t sent_delta = sent_now - push_tally_sent_;
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        std::fprintf(stderr,
                     "host: push tally fps=%d dues=%llu posted=%llu ran=%llu "
                     "sent=%llu held=%llu declined=%llu inflight=%d "
                     "window=%d\n",
                     clock.fps(), static_cast<unsigned long long>(due_delta),
                     static_cast<unsigned long long>(posted_now -
                                                     push_tally_posted_),
                     static_cast<unsigned long long>(ran_now - push_tally_ran_),
                     static_cast<unsigned long long>(sent_delta),
                     static_cast<unsigned long long>(tally->held.load()),
                     static_cast<unsigned long long>(tally->declined.load()),
                     worst_inflight, worst_window);
      }
      if (due_delta > 0 && sent_delta == 0) {
        diag().log(diag_level::info, "video.push",
                   "clock due, no picture sent",
                   {{"ticks", std::to_string(due_delta)},
                    {"posted", std::to_string(posted_now - push_tally_posted_)},
                    {"ran", std::to_string(ran_now - push_tally_ran_)},
                    {"waiting", std::to_string(tally->held.load())},
                    {"declined", std::to_string(tally->declined.load())},
                    {"sessions", std::to_string(viewers)},
                    {"inflight", std::to_string(worst_inflight)},
                    {"window", std::to_string(worst_window)},
                    {"ack_age_ms", std::to_string(worst_ack_age_ms)},
                    {"fps", std::to_string(clock.fps())}});
      }
      push_tally_ms_ = now_ms;
      push_tally_due_ = due_now;
      push_tally_posted_ = posted_now;
      push_tally_ran_ = ran_now;
      push_tally_sent_ = sent_now;
    }
  }
}

bool session_supervisor::desktop_viewer_attached() const {
  for (const session_info& peer : registry_->snapshot()) {
    if (!peer.authenticated) continue;
    if (!intent_wants_video(peer.intent)) continue;
    // A desktop page that declared its channels without video is the same
    // case as a files/chat tab: it never receives a picture, so it must not
    // keep the capture thread running.
    if (!protocol::channels_want_video(peer.channels)) continue;
    return true;
  }
  return false;
}

void session_supervisor::run() {
  using namespace std::chrono;
  const auto tick = milliseconds(250);
  // Baseline the display at the moment the supervisor starts, not at its first
  // tick: a switch that lands in the first second would otherwise be recorded
  // silently and the other viewers would never hear about it.
  int last_display = options_.display_index
                         ? options_.display_index->load()
                         : (options_.capture
                                ? options_.capture->current_display()
                                : -1);
  if (last_display < 0 && options_.capture) {
    last_display = options_.capture->current_display();
  }
  while (running_.load()) {
    for (int i = 0; i < 4 && running_.load(); ++i) {
      std::this_thread::sleep_for(tick);
    }
    if (!running_.load()) break;

    // Per-session drop trend: one reading a second, taken here rather than by
    // the stats panel, so the history keeps running while no panel is open.
    // A viewer that was losing frames and then settled still reads as settled
    // the moment the panel reopens instead of starting from zero.
    registry_->sample_drop_rates(now_ms());

    // Retained `.part` files from a dropped session expire even when no new
    // file action arrives to sweep them lazily.
    file_transfer::sweep_orphans();

    // One scan decides whether the capture thread sleeps, and it runs before
    // this tick builds any verdict out of it. The codec plan further down only
    // counts a viewer that has already declared a decoder and the push clock;
    // a desktop viewer that pulls frames has the video channel from its hello
    // and needs pixels from then on. Deciding the sleep from the plan told
    // such a viewer `paused` in its own capture-stats once a second, and a
    // hello that landed after the plan's scan had its wake undone by the same
    // tick (`paused` in the message, `idle` from /api/stats a millisecond
    // later). The empty registry is the only case that stops the thread.
    if (options_.capture) {
      const bool watching = desktop_viewer_attached();
      if (options_.capture->active() != watching) {
        options_.capture->set_active(watching);
      }
    }

    // AV1 patches are only safe when every watching session can decode them:
    // a tile-only viewer would miss the rectangles removed from the base
    // frame. Re-evaluate once a second as sessions come and go.
    if (options_.capture) {
      bool live = false;
      bool all_stream = true;
      bool all_h264_stream = true;
      bool all_vp9_stream = true;
      bool all_vp8_stream = true;
      /// The decoders of every live viewer, for the union-with-coverage plan.
      std::vector<viewer_stream_caps> viewer_caps;
      /// A live viewer asked for a preset that must not be chroma-subsampled
      /// (高清/真彩色). The low-delay 4:2:0 stream is then kept off so the BGRA
      /// tile path is what actually reaches that viewer.
      bool no_subsampling = false;
      int viewers = 0;
      // A tab that is gone but left its socket half-open keeps its hello
      // capabilities in the registry for minutes, and one such session with a
      // stale codec list vetoed the codec every live viewer could take. A
      // viewer that sent nothing (no pong, no frame request, no stats) for
      // this long no longer counts.
      constexpr uint64_t kViewerIdleMs = 30000;
      const uint64_t seen_now = now_ms();
      const auto still_watching = [seen_now](const session_info& peer) {
        const uint64_t last = peer.last_seen_ms != 0 ? peer.last_seen_ms
                                                     : peer.connected_ms;
        return seen_now >= last && seen_now - last <= kViewerIdleMs;
      };
      for (const session_info& peer : registry_->snapshot()) {
        if (!peer.authenticated) continue;
        if (!still_watching(peer)) continue;
        if (peer.no_subsampling) no_subsampling = true;
        // A session that neither receives the push clock nor advertised any
        // video decoder is a control/chat/file client, not a viewer. Counting
        // it in the "all viewers can decode X" test made a single such
        // session disable the stream for every real viewer.
        const bool video_viewer =
            intent_wants_video(peer.intent) &&
            (peer.push_enabled || peer.av1_stream || peer.h264_stream ||
             peer.vp9_stream || peer.vp8_stream);
        if (!video_viewer) continue;
        live = true;
        ++viewers;
        if (!peer.av1_stream) all_stream = false;
        if (!peer.h264_stream) all_h264_stream = false;
        if (!peer.vp9_stream) all_vp9_stream = false;
        if (!peer.vp8_stream) all_vp8_stream = false;
        viewer_stream_caps caps;
        caps.av1 = peer.av1_stream;
        caps.h264 = peer.h264_stream;
        caps.vp9 = peer.vp9_stream;
        caps.vp8 = peer.vp8_stream;
        viewer_caps.push_back(caps);
      }
      // Video frames the transports discarded locally (the relay's egress
      // budget or a bounded TCP backlog). They are part of the same
      // captured-but-never-decoded story as the frames a slow session skips,
      // so they feed the pipeline's `dropped` summary. The log is throttled:
      // a sustained backlog is one line per two seconds, not one per frame.
      uint64_t video_drops = 0;
      {
        for (const session_info& peer : registry_->snapshot()) {
          if (!peer.authenticated) continue;
          const std::shared_ptr<session_transport> transport =
              peer.transport.lock();
          if (!transport) continue;
          const uint64_t drops = transport->take_video_drops();
          if (drops == 0) continue;
          // Keep a lifetime total on the session record: the transport's
          // counter is take-and-reset, so without this a burst of drops is
          // only visible in the aggregate log and the panel cannot say which
          // viewer it belonged to.
          registry_->note_egress_drops(peer.id, drops);
          video_drops += drops;
        }
        if (video_drops > 0) {
          video_pipeline().note_dropped(video_drops);
          if (last_video_drop_log_ms_ == 0 ||
              seen_now - last_video_drop_log_ms_ >= 2000) {
            last_video_drop_log_ms_ = seen_now;
            diag().log(diag_level::info, "video.drop", std::string(),
                       {{"reason", "budget"},
                        {"frames", std::to_string(video_drops)}});
          }
        }
      }
      // Weight-based QoS: the slowest live viewer decides. Its painted frame
      // rate, dropped frames and measured RTT move the encoder around the
      // toolbar's anchors; a still screen (no viewers producing frames) never
      // moves anything.
      {
        double slowest_fps = 0.0;
        int worst_dropped = 0;
        double worst_rtt = 0.0;
        for (const session_info& peer : registry_->snapshot()) {
          if (!peer.authenticated || !still_watching(peer)) continue;
          if (peer.viewer_stats_ms == 0 ||
              now_ms() - peer.viewer_stats_ms > 3000) {
            continue;
          }
          if (peer.viewer_paint_fps > 0) {
            slowest_fps = slowest_fps <= 0.0
                              ? peer.viewer_paint_fps
                              : (std::min)(slowest_fps, peer.viewer_paint_fps);
          }
          worst_dropped = (std::max)(worst_dropped, peer.viewer_dropped);
          worst_rtt = (std::max)(worst_rtt, peer.viewer_rtt_ms);
        }
        stream_qos::input qin;
        qin.paint_fps = slowest_fps;
        qin.target_fps = options_.capture->target_fps();
        qin.dropped = worst_dropped;
        qin.rtt_ms = worst_rtt;
        // Frames the host had to discard on the way out (the same drops that
        // send `stream-gap`) mean the bitrate does not fit the link even when
        // the queueing delay looks small: that delay is measured at send time,
        // so a burst the egress budget refuses never shows up in it.
        qin.host_drops = video_drops > 1000000
                             ? 1000000
                             : static_cast<int>(video_drops);
        // Queueing delay is the primary pressure signal: the time a picture
        // already waits in the host between capture and send. The pipeline
        // window is not reset here (take() owns the 2 s summary), so peek is
        // the cheapest source and stays consistent with `video.pipeline`.
        const pipeline_snapshot pipeline = video_pipeline().peek();
        if (pipeline.sent > 0) {
          qin.queue_delay_ms =
              static_cast<double>(pipeline.age_p95_us) / 1000.0;
        }
        qin.demand = viewers > 0;
        if (qos_.note(qin, seen_now)) {
          const stream_qos::output q = qos_.state();
          options_.capture->set_stream_qos(q.bitrate_scale, q.qp_offset,
                                           q.force_cbr);
          // One line per move, with the dwell it honoured: this is what makes
          // a 5↔10 fps sawtooth visible instead of guessed at.
          const stream_qos::change move = qos_.last_change();
          if (move != stream_qos::change::none) {
            char scale[32] = {};
            std::snprintf(scale, sizeof(scale), "%.3f", q.bitrate_scale);
            std::vector<diag_field> fields;
            fields.push_back({"action", move == stream_qos::change::down
                                           ? "down"
                                           : "up"});
            fields.push_back({"scale", scale});
            fields.push_back({"reason", qos_.last_reason()});
            fields.push_back(
                {"dwell_ms", std::to_string(qos_.last_dwell_ms())});
            diag().log(diag_level::info, "quality.qos", std::string(), fields);
          }
        }
      }
      // The host settings page can switch AV1 off entirely; it still only
      // runs when every watching client can decode it.
      const bool enabled =
          !options_.auth || options_.auth->settings().av1_enabled;
      // The host's global codec preference is read before the admission
      // tests: an explicitly pinned encoder changes them (no tile fallback,
      // and 4:2:0 wins over a truecolour request).
      const std::string preference =
          options_.auth ? options_.auth->settings().stream_codec : "auto";
      const std::string video_mode =
          options_.auth ? options_.auth->settings().video_mode : "tiles";
      const bool explicit_codec = is_explicit_stream_codec(preference);
      // The secure desktop cannot use tiles: it is captured through the
      // helper at a few frames per second, so a pinned "tiles" is ignored
      // there and the stream is always forced.
      const bool secure_desktop =
          options_.capture && options_.capture->is_secure_desktop();
      // Single-frame AV1 is retired, so the hello's `av1` flag is gone and the
      // permission now follows the low-delay stream capability. Without this
      // the pinned/laddered AV1 was always refused and silently fell back to
      // H.264.
      // What this host can actually encode. The viewer set only says what is
      // decodable; a Windows build without libvpx still has NVENC H.264, and
      // choosing a codec this host cannot encode made the capture fail to
      // create an encoder and stay on tiles forever.
      host_stream_caps host_caps;
      for (const video_encoder_backend& backend : video_encoder_backends()) {
        if (!backend.available) continue;
        host_caps.av1 = host_caps.av1 || backend.av1_stream;
        host_caps.h264 = host_caps.h264 || backend.h264_stream;
        host_caps.vp9 = host_caps.vp9 || backend.vp9_stream;
        host_caps.vp8 = host_caps.vp8 || backend.vp8_stream;
        if (backend.hardware && backend.av1_stream) host_caps.av1_hardware = true;
      }
      // Auto mode keeps the union of what the viewers decode: the best rung
      // any viewer decodes becomes the primary, and one more rung covers the
      // viewers the primary cannot. AV1 seeds that primary only when this
      // host has a hardware encoder or measured its CPU encoder fast enough,
      // and a 4:4:4 request keeps every 4:2:0 stream off in non-stream modes;
      // an explicit pin overrides both.
      bool cpu_av1_fast = false;
      const bool no_subsampling_requested =
          effective_no_subsampling(no_subsampling, preference);
      const bool stream_only = stream_only_for(video_mode, preference);
      if (!explicit_codec && !(no_subsampling_requested && !stream_only) &&
          enabled && host_caps.av1 && !host_caps.av1_hardware) {
        // `molink-av1-bench` times a current SVT-AV1 at ~11 ms per 1080p
        // frame, so the host now measures its own encoder and AV1 joins the
        // ladder when that number leaves room for the rest of the pipeline
        // (see av1_speed.h).
        cpu_av1_fast = av1_cpu_fast();
      }
      const bool av1_auto = enabled && host_caps.av1 &&
                            (host_caps.av1_hardware || cpu_av1_fast);
      const stream_gate_result gate = evaluate_stream_gate(
          video_mode, preference, viewer_caps, host_caps, enabled, av1_auto,
          live, viewers, no_subsampling, secure_desktop);
      const stream_routing plan = gate.plan;
      const bool pinned_stream_mode = gate.pinned_stream_mode;
      const bool declared_without_plan = gate.declared_without_plan;
      const bool codec_available = gate.codec_available;
      const bool allow = plan.usable && plan.primary == stream_choice::av1;
      // A stream round is only worth starting when the plan covers every live
      // viewer. A pair that leaves someone without a decodable stream keeps
      // the picture on tiles instead of starting it and waiting for frames
      // that viewer can never decode.
      const bool can_stream = plan.usable;
      if (std::getenv("MOLINK_AV1_LOG") != nullptr && allow != av1_allowed_) {
        std::fprintf(stderr, "host: av1 allowed=%d\n", allow ? 1 : 0);
        av1_allowed_ = allow;
      }
      // Single-frame AV1 (per-rectangle patches and full-screen intra) is
      // retired: on this hardware it re-initialises the encoder per rectangle
      // and falls back to tiles under movement, which is exactly the "AV1 is
      // slower and larger" behaviour that was reported. AV1 now means the
      // low-delay stream only; the stream encoder below is the sole AV1 path.
      options_.capture->set_av1_allowed(false);
      if (options_.capture) {
        // "stream" forces the stream unless the viewer picked tiles by hand;
        // "auto" and "tiles" release it, and the capture's stream_policy
        // decides from the movement average. Re-read every tick so a toolbar
        // choice takes effect without reconnecting.
        const int enter_percent =
            options_.auth ? options_.auth->settings().stream_enter_percent : 15;
        // `codec_available` keeps the lock off while the pinned encoder
        // cannot run on this host; the viewer gets an explicit
        // "codec unavailable" status instead of a frozen stream.
        apply_video_mode(*options_.capture, video_mode, preference,
                         enter_percent, secure_desktop, codec_available,
                         gate.fallback ? 1 : 0);
        options_.capture->set_av1_enabled(enabled);
        // Publish the allowed set and the fallback bit together, and never
        // hand stream-only mode an empty allowed set: capture walks the host
        // fallback ladder instead of rolling back to tiles.
        options_.capture->set_stream_plan(gate.keep_av1, gate.keep_vp9,
                                          gate.keep_vp8, gate.keep_h264,
                                          gate.fallback);
        // A coverage conflict (a viewer declared decoders this host cannot
        // encode) hands the picture back to tiles: leave the stream-only
        // promise off this tick, otherwise capture keeps walking the host
        // ladder and sends a stream the viewer cannot decode.
        if (declared_without_plan && !secure_desktop) {
          options_.capture->set_stream_always(false);
        }
      }
      // An explicit encoder is a lock: it also overrides a "tiles" video
      // mode. Only the explicit "tiles" preference itself means tiles.
      const bool stream_allowed = gate.stream_allowed;
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        static int last_keep_gate = -1;
        const int keep_bits = (gate.keep_av1 ? 1 : 0) |
                              (gate.keep_vp9 ? 2 : 0) |
                              (gate.keep_vp8 ? 4 : 0) |
                              (gate.keep_h264 ? 8 : 0);
        if (keep_bits != last_keep_gate) {
          last_keep_gate = keep_bits;
          std::fprintf(stderr,
                       "host: stream gate stream=%d live=%d viewers=%d "
                       "allowed=%d plan_usable=%d declared_without_plan=%d "
                       "no_subsampling=%d preference=%s video_mode=%s\n",
                       static_cast<int>(gate.stream), live ? 1 : 0, viewers,
                       stream_allowed ? 1 : 0, plan.usable ? 1 : 0,
                       declared_without_plan ? 1 : 0, no_subsampling ? 1 : 0,
                       preference.c_str(), video_mode.c_str());
        }
      }
      // While the secure desktop is in front, keep renewing the forced-stream
      // window: a one-shot request expired after ten seconds and the static
      // logon screen fell back to tiles in the middle of a login.
      if (secure_desktop && options_.capture) {
        options_.capture->request_stream(2500);
      }
      // A session that just joined starts on the stream, not on tiles: the
      // first tile keyframe of a full screen is the expensive one and made
      // the first seconds stutter. The movement rule takes over after this
      // window, so a still screen still settles on tiles ten seconds in.
      if (live && !had_viewers_ &&
          (stream_allowed && (can_stream || pinned_stream_mode)) &&
          options_.capture) {
        options_.capture->request_stream(kJoinStreamMs);
        had_viewers_ = true;
      } else if (!live) {
        had_viewers_ = false;
      }
      // The supervisor's gate already decided which encoders stay open in
      // stream-only mode; non-stream modes keep the plan's primary/secondary.
      const stream_choice stream = gate.stream;
      // Tell viewers when an explicit codec cannot run here. The status is
      // sent on change only; `available` false keeps the picture on tiles but
      // the UI names the encoder instead of pretending it is running.
      {
        static std::string reported_codec;
        static bool reported_available = true;
        if (preference != reported_codec ||
            codec_available != reported_available) {
          reported_codec = preference;
          reported_available = codec_available;
          uvcpp_json status;
          status["type"] = "codec-status";
          status["codec"] = preference;
          status["available"] = codec_available;
          // This runs on the supervisor thread. The transports are loop
          // affine, so hop the actual send onto the app loop instead of
          // touching a connection from here.
          auto deliver_status = [registry = registry_, status] {
            for (const session_info& peer : registry->snapshot()) {
              if (!peer.authenticated) continue;
              const std::shared_ptr<session_transport> transport =
                  peer.transport.lock();
              if (transport) send_json(transport.get(), status);
            }
          };
          if (options_.post) {
            options_.post(std::move(deliver_status));
          } else {
            deliver_status();
          }
        }
      }
      if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
        static int last_stream = -1;
        static int last_secondary = -2;
        if (static_cast<int>(stream) != last_stream ||
            static_cast<int>(plan.secondary) != last_secondary) {
          last_stream = static_cast<int>(stream);
          last_secondary = static_cast<int>(plan.secondary);
          std::fprintf(stderr,
                       "host: stream choice=%d primary=%d secondary=%d "
                       "usable=%d (all av1=%d h264=%d vp9=%d vp8=%d secure=%d)\n",
                       static_cast<int>(stream),
                       static_cast<int>(plan.primary),
                       static_cast<int>(plan.secondary),
                       plan.usable ? 1 : 0, all_stream ? 1 : 0,
                       all_h264_stream ? 1 : 0, all_vp9_stream ? 1 : 0,
                       all_vp8_stream ? 1 : 0, secure_desktop ? 1 : 0);
          for (const session_info& peer : registry_->snapshot()) {
            if (!peer.authenticated) continue;
            std::fprintf(stderr,
                         "host: viewer %u av1_stream=%d h264=%d vp9=%d vp8=%d "
                         "push=%d image=%d transport=%d idle_ms=%llu\n",
                         peer.id, peer.av1_stream ? 1 : 0,
                         peer.h264_stream ? 1 : 0, peer.vp9_stream ? 1 : 0,
                         peer.vp8_stream ? 1 : 0, peer.push_enabled ? 1 : 0,
                         peer.has_image ? 1 : 0,
                         peer.transport.expired() ? 0 : 1,
                         static_cast<unsigned long long>(
                             now_ms() - (peer.last_seen_ms != 0
                                             ? peer.last_seen_ms
                                             : peer.connected_ms)));
          }
        }
        // What the viewer's own pipeline achieved, once a second: a page that
        // paints far below the wire rate is the limit, not the encoder.
        for (const session_info& peer : registry_->snapshot()) {
          if (!peer.authenticated) continue;
          std::fprintf(stderr,
                       "host: stats viewer %u paint=%.1f dropped=%d rx=%.0f "
                       "image=%d seq=%lld tile_in_bytes=%llu "
                       "tile_out_bytes=%llu tile_frames=%llu\n",
                       peer.id, peer.viewer_paint_fps, peer.viewer_dropped,
                       peer.viewer_rx_rate, peer.has_image ? 1 : 0,
                       static_cast<long long>(peer.last_capture_seq),
                       static_cast<unsigned long long>(
                           peer.tile_state
                               ? peer.tile_state->in_bytes.load()
                               : 0),
                       static_cast<unsigned long long>(
                           peer.tile_state
                               ? peer.tile_state->out_bytes.load()
                               : 0),
                       static_cast<unsigned long long>(
                           peer.tile_state
                               ? peer.tile_state->frames.load()
                               : 0));
        }
      }
      // The union plan above already applied every kept rung to the capture.
      // Writing vp8/vp9 again from the single primary here would clear the
      // secondary encoder's flag on every tick, so the viewer that needs the
      // second rung would fall back to tiles even though the plan covers it.
      // Whether the thread sleeps was already settled at the top of this tick:
      // `live` only counts viewers that declared a decoder, which is the wrong
      // question for a viewer that pulls frames.

    }

    // Back-pressure from the viewers. A client that keeps dropping frames, or
    // paints far below the rate it asked for, is the limit: no amount of host
    // CPU makes its pipeline faster, so the capture sends less detail instead
    // of letting the client's own controller collapse to the minimum rate.
    if (options_.capture) {
      const uint64_t now_ms = static_cast<uint64_t>(
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now().time_since_epoch())
              .count());
      const int target = options_.capture->target_fps();
      bool behind = false;
      double slowest_fps = 0.0;
      for (const session_info& peer : registry_->snapshot()) {
        if (!peer.authenticated || !peer.has_image) continue;
        if (peer.viewer_stats_ms == 0 ||
            now_ms - peer.viewer_stats_ms > 3000) {
          continue;
        }
        if (peer.viewer_dropped >= 3) behind = true;
        if (target > 0 && peer.viewer_paint_fps > 0) {
          if (peer.viewer_paint_fps < target * 0.6) behind = true;
          slowest_fps = slowest_fps <= 0.0
                            ? peer.viewer_paint_fps
                            : (std::min)(slowest_fps, peer.viewer_paint_fps);
        }
      }
      if (behind) {
        ++viewer_behind_streak_;
      } else {
        viewer_behind_streak_ = 0;
      }
      options_.capture->set_viewer_pressure(viewer_behind_streak_ >= 2);
      // The quality ladder moves on the same feedback, but only while the
      // host actually produced frames: a static screen sends almost nothing,
      // and "no packets because nothing changed" is not a stall.
      const capture_stats rate_stats = options_.capture->stats();
      const bool demand = last_capture_at_.time_since_epoch().count() != 0 &&
                          rate_stats.frames > last_capture_frames_ + 2;
      options_.capture->note_viewer_rate(slowest_fps, target, demand, now_ms);
    }

    // Once a second, report the rate the capture thread achieved and how long
    // it spends building/encoding one frame. A client cannot tell a slow host
    // from a static screen on its own; together with latency and dropped
    // frames this lets its frame-rate controller lower the requested rate when
    // the encoder (CPU) is the bottleneck.
    if (options_.capture && options_.post && registry_->has_authenticated()) {
      const capture_stats stats = options_.capture->stats();
      const auto now = std::chrono::steady_clock::now();
      if (last_capture_at_.time_since_epoch().count() == 0) {
        last_capture_at_ = now;
        last_capture_frames_ = stats.frames;
      } else {
        const double seconds =
            std::chrono::duration<double>(now - last_capture_at_).count();
        double fps = 0.0;
        if (seconds > 0.0 && stats.frames >= last_capture_frames_) {
          fps = static_cast<double>(stats.frames - last_capture_frames_) /
                seconds;
        }
        last_capture_at_ = now;
        last_capture_frames_ = stats.frames;
        // The verdict rides along with the rate: a viewer cannot poll
        // `/api/stats`, and a frozen picture is the one case it has to explain
        // (`state=stalled`, reads keep failing while it waits). Same
        // thresholds as the stats page and the `video.pipeline` line.
        const pipeline_snapshot pipe = video_pipeline().peek();
        const std::string message = capture_stats_message(
            fps, options_.capture->target_fps(),
            static_cast<double>(options_.capture->build_time_us()) / 1000.0,
            options_.capture->active(),
            classify_capture_liveness(pipe.sampled, pipe.since_read_us,
                                      pipe.since_frame_us,
                                      options_.capture->active()));
        auto registry_ref = registry_;
        auto post = options_.post;
        post([registry_ref, message] {
          for (const session_info& peer : registry_ref->snapshot()) {
            if (!peer.authenticated) continue;
            const std::shared_ptr<session_transport> transport =
                peer.transport.lock();
            if (transport) {
              transport->send_text(transport_channel::control, message);
            }
          }
        });
      }
    }

    // Once a second, tell every session with a picture which 128 px cells
    // changed and when. A client compares this with the frames it applied and
    // asks for the cells it missed, so one lost refresh cannot leave a stale
    // rectangle on screen forever.
    if (options_.capture && options_.post && registry_->has_authenticated()) {
      std::vector<uint8_t> clock;
      if (options_.capture->tile_clock(clock)) {
        auto registry_ref = registry_;
        auto post = options_.post;
        const uint64_t now = epoch_us();
        post([registry_ref, clock = std::move(clock), now] {
          for (const session_info& peer : registry_ref->snapshot()) {
            if (!peer.authenticated || !peer.has_image) continue;
            const std::shared_ptr<session_transport> transport =
                peer.transport.lock();
            if (!transport) continue;
            std::vector<uint8_t> bytes;
            std::string error;
            if (!protocol::encode_packet_into(
                    bytes,
                    static_cast<uint8_t>(protocol::packet_type::tile_clock), 0,
                    peer.id, 0, now, clock.data(), clock.size(), error)) {
              continue;
            }
            transport->send_binary(transport_channel::video, bytes.data(),
                                   bytes.size());
          }
        });
      }
    }

    // The two-second media timeline. Step one is measurement: these numbers
    // say whether a stall is a slow grab, a slow encode, a send backlog, or a
    // viewer that had to skip frames. Per-frame detail stays behind
    // MOLINK_DIAG_LEVEL=debug; the default file gets one line here.
    if (options_.capture) {
      if (!registry_->has_authenticated()) {
        // No viewer: drop the window instead of writing a line of zeros.
        if (video_pipeline().due()) video_pipeline().take();
      } else if (video_pipeline().due()) {
        const pipeline_snapshot stats = video_pipeline().take();
        char kbps[32] = {};
        std::snprintf(kbps, sizeof(kbps), "%.1f", stats.kbps);
        std::vector<diag_field> fields;
        fields.push_back({"frames_captured", std::to_string(stats.captured)});
        fields.push_back({"frames_encoded", std::to_string(stats.encoded)});
        fields.push_back({"frames_sent", std::to_string(stats.sent)});
        fields.push_back({"dropped", std::to_string(stats.dropped)});
        fields.push_back({"queue_depth", std::to_string(stats.queue_depth)});
        fields.push_back(
            {"age_p95_ms", std::to_string(stats.age_p95_us / 1000)});
        fields.push_back({"encode_p95_us", std::to_string(stats.encode_p95_us)});
        fields.push_back({"kbps", kbps});
        fields.push_back(
            {"trigger_delay_p95_ms",
             std::to_string(stats.trigger_delay_p95_us / 1000)});
        fields.push_back(
            {"input_delay_p95_ms",
             std::to_string(stats.input_delay_p95_us / 1000)});
        // Screen-read cost of the capture thread over the same window. On X11
        // the reads that are still taken are the ones the damage watch could
        // not rule out; `grab_skips` counts the slots it did rule out, so
        // grabs + skips is the sampling rate the loop ran at.
        fields.push_back({"grabs", std::to_string(stats.grabs)});
        fields.push_back({"grab_skips", std::to_string(stats.grab_skips)});
        // Liveness of the capture thread. A still desktop keeps `since_frame`
        // growing while `since_read` stays at the sampling floor; a thread
        // that stopped makes both grow. Zero means "no frame/read yet".
        fields.push_back(
            {"since_frame_ms", std::to_string(stats.since_frame_us / 1000)});
        fields.push_back(
            {"since_read_ms", std::to_string(stats.since_read_us / 1000)});
        // The same thresholds `/api/stats` applies: a still desktop reads
        // `idle`, a host with no viewer reads `paused`, and `stalled` is the
        // one an operator has to act on.
        fields.push_back(
            {"state", capture_liveness_name(classify_capture_liveness(
                          stats.sampled, stats.since_read_us,
                          stats.since_frame_us,
                          options_.capture->active()))});
        fields.push_back(
            {"grab_p95_ms", std::to_string(stats.grab_p95_us / 1000)});
        // A partial read of a small damaged rectangle lands under a
        // millisecond, where the millisecond column reads 0. The microsecond
        // value is what separates "cheap" from "free".
        fields.push_back(
            {"grab_p95_us", std::to_string(stats.grab_p95_us)});
        // Partial reads answer the other half of "what does the timer cost":
        // how many of those grabs read only a damaged rectangle, and how big
        // the last one was. Zero on backends that always read the screen.
        if (options_.capture) {
          const capture_stats capture = options_.capture->stats();
          fields.push_back({"rect_grabs", std::to_string(capture.rect_grabs)});
          if (capture.rect_grabs > 0) {
            fields.push_back({"grab_region", std::to_string(capture.last_dirty_w) +
                                                 "x" +
                                                 std::to_string(capture.last_dirty_h)});
          }
          // Tiles compared against tiles on the screen for the last published
          // frame: after a partial read this is the diff cost that is left.
          if (capture.last_tile_total > 0) {
            fields.push_back(
                {"tile_scan", std::to_string(capture.last_tile_scan) + "/" +
                                  std::to_string(capture.last_tile_total)});
          }
          // What the damage source reported: several rectangles whose union
          // covers the screen is why a slot with two small changes still read
          // everything (X11 reports one cumulative box per event).
          if (capture.last_damage_rects > 0) {
            fields.push_back(
                {"damage_rects", std::to_string(capture.last_damage_rects)});
            fields.push_back(
                {"damage_area", std::to_string(capture.last_damage_area)});
          }
        }
        fields.push_back(
            {"grab_max_ms", std::to_string(stats.grab_max_us / 1000)});
        for (std::size_t i = 0;
             i < static_cast<std::size_t>(capture_trigger::count); ++i) {
          fields.push_back(
              {std::string("trig_") +
                   capture_trigger_name(static_cast<capture_trigger>(i)),
               std::to_string(stats.triggers[i])});
        }
        fields.push_back(
            {"target_fps", std::to_string(options_.capture->target_fps())});
        fields.push_back(
            {"window_ms", std::to_string(stats.window_us / 1000)});
        diag().log(diag_level::info, "video.pipeline", std::string(), fields);
      }
    }

    // Audio bandwidth: sent and gate-muted packets, the window rate, and the
    // format that was actually on the wire. A silent stretch reports
    // sent_packets=0 with kbps near zero; the ratio between quality tiers is
    // visible with one viewer.
    if (options_.audio) {
      const auto now = std::chrono::steady_clock::now();
      if (last_audio_stats_at_.time_since_epoch().count() == 0) {
        last_audio_stats_at_ = now;
      } else if (now - last_audio_stats_at_ >= std::chrono::seconds(5)) {
        last_audio_stats_at_ = now;
        const audio_hub_stats stats = options_.audio->take_stats();
        if (stats.listeners > 0) {
          char kbps[32] = {};
          std::snprintf(kbps, sizeof(kbps), "%.1f", stats.kbps);
          diag().log(
              diag_level::info, "audio.stats", std::string(),
              {{"sent_packets", std::to_string(stats.sent_packets)},
               {"muted_packets", std::to_string(stats.muted_packets)},
               {"kbps", kbps},
               {"rate", std::to_string(stats.sample_rate)},
               {"channels", std::to_string(stats.channels)}});
        }
      }
    }

    // Safety net for a backend whose watcher missed a change. The watcher
    // normally announces first and records the key, so this poll is a no-op;
    // when it is not, it uses the same active-session route and per-session
    // echo table.
    if (options_.clipboard && options_.clipboard->available() &&
        registry_->has_authenticated() &&
        !g_clipboard_sync.fetch_pending.exchange(true)) {
      auto registry_ref = registry_;
      auto post = options_.post;
      const std::string device = options_.device_id;
      const std::shared_ptr<auth_state> auth = options_.auth;
      const std::shared_ptr<clipboard_service> clipboard = options_.clipboard;
      options_.clipboard->request_rich_text(
          [registry_ref, post, device, auth, clipboard](
              clipboard_rich_text value) {
            g_clipboard_sync.fetch_pending.store(false);
            std::string text = std::move(value.text);
            std::string html = std::move(value.html);
            if (text.empty() || text.size() > 192 * 1024) return;
            if (html.size() > kMaxClipboardHtmlBytes) html.clear();
            const std::string hash = clipboard_hash(text);
            const std::string key = clipboard_text_key(hash, text.size());
            if (clipboard_same_as_last_text(key)) return;
            clipboard_reset_files_signature();
            // The watcher reads the same value on its own schedule; whichever
            // path claims the copy first announces it, the other one sees the
            // claim and stays quiet (issue #670). The platform generation
            // names the copy, so a watcher notice that arrives after the time
            // window is still recognised as the copy this poll claimed.
            const uint64_t generation =
                clipboard != nullptr ? clipboard->content_generation() : 0;
            if (!clipboard_claim_host_copy(key, /*watch=*/false, generation)) {
              return;
            }
            // Same fan-out as the watcher, from the poll: one announce line,
            // one set of counters, `source=poll`. This path keeps the
            // delivered-echo check the watcher leaves out — the poll re-reads
            // the same value for a while, and a value already handed to this
            // viewer is not a fresh copy.
            deliver_host_text(registry_ref, post, std::move(text),
                              std::move(html), std::move(hash), std::move(key),
                              std::move(device), auth, "poll", true);
          });
    }

    // Explorer file lists use CF_HDROP, not text. Describe them whenever the
    // list changes; a client downloads the contents over the file channel.
    if (options_.clipboard && options_.clipboard->available() &&
        registry_->has_authenticated() &&
        !g_clipboard_sync.files_pending.exchange(true)) {
      auto registry_ref = registry_;
      auto post = options_.post;
      const std::shared_ptr<clipboard_service> clipboard = options_.clipboard;
      const std::shared_ptr<auth_state> auth = options_.auth;
      options_.clipboard->request_files(
          [registry_ref, post, clipboard,
           auth](std::vector<clipboard_file> files) {
            g_clipboard_sync.files_pending.store(false);
            files.erase(std::remove_if(files.begin(), files.end(),
                                       [](const clipboard_file& file) {
                                         return !clipboard_file_is_announceable(
                                             file);
                                       }),
                        files.end());
            if (files.empty()) return;
            // The watcher (or a snapshot, or the host's own write) already
            // claimed this list: let that path announce the copy instead of
            // consuming the claim here and then standing down for the echo.
            const std::string signature = clipboard_files_signature(files);
            if (clipboard_same_as_last_files(signature)) return;
            publish_clipboard_files(registry_ref, post, std::move(files),
                                    clipboard && clipboard->nested_rdp(),
                                    clipboard_allow_broadcast(auth),
                                    clipboard ? clipboard->content_generation()
                                              : 0,
                                    /*respect_delivered_echo=*/true);
          });
    }

    const uint64_t now = now_ms();
    if (options_.lock &&
        options_.lock->should_lock(now, registry_->has_authenticated())) {
      options_.lock->lock();
      std::fprintf(stderr, "molink: UI locked after %d seconds idle\n",
                   options_.lock->timeout_seconds());
    }
    // Keeping the capture thread awake is settled at the top of the tick (see
    // the `desktop_viewer_attached()` gate), before any verdict reads it. A
    // second scan here ran after the capture-stats message had already been
    // built, which is how a viewer could be told `paused` and have /api/stats
    // answer `idle` for the same millisecond.

    const std::vector<session_info> sessions = registry_->snapshot();
    if (options_.capture) {
      // A switch announced by the control handler already reached every
      // viewer; adopting its index here keeps this poll from sending the same
      // event a second time.
      if (options_.display_index) {
        last_display = options_.display_index->load();
      }
      // The capture target is host-wide; tell every other session when one of
      // them switches monitors so their selector does not go stale.
      // A hotplug, resolution or rotation change also reaches the viewers.
      // The capture backend detects it (indices, sizes and the primary flag
      // included), and this is the one place that turns it into a control
      // message. Consuming the notice first also settles `last_display`, so
      // the index-only fallback below does not send a second, poorer message
      // for the same change.
      display_change_notice notice;
      const bool layout_changed =
          options_.capture->take_display_change(notice) &&
          notice.reason != display_change_reason::none;
      if (layout_changed) {
        last_display = notice.index;
        if (options_.display_index) options_.display_index->store(notice.index);
        const uvcpp_json message = display_change_json(
            notice.index, notice.width, notice.height, notice.scale,
            notice.primary, notice.displays,
            display_change_reason_name(notice.reason));
        // The injector must follow the new monitor immediately: a click that
        // arrives before the next input message would otherwise land at the
        // old monitor's offset. This is the same rectangle sync_input_rect()
        // computes per input, pushed once per layout change.
        if (options_.input) {
          const display_info current =
              options_.capture->current_display_info();
          if (current.input_width > 0 && current.input_height > 0) {
            auto input = options_.input;
            app_.post([input, current] {
              input->set_display_rect(current.x, current.y,
                                      current.input_width,
                                      current.input_height);
            });
          }
        }
        for (const session_info& s : sessions) {
          if (!s.authenticated) continue;
          const uint32_t id = s.id;
          app_.post([registry = registry_, id, message] {
            const auto live = registry->find(id);
            if (!live) return;
            const std::shared_ptr<session_transport> transport =
                live->transport.lock();
            if (transport) send_json(transport.get(), message);
          });
        }
      }

      // `layout_changed` sets `last_display` to the notice's index, so this
      // only fires when the two disagree: a manual switch raced the hotplug.
      // Sending the actual selection then keeps the selector honest.
      const int display = options_.capture->current_display();
      if (last_display < 0) {
        last_display = display;
        if (options_.display_index) options_.display_index->store(display);
      } else if (display != last_display) {
        last_display = display;
        if (options_.display_index) options_.display_index->store(display);
        const std::vector<display_info> all = options_.capture->displays();
        const display_info current = options_.capture->current_display_info();
        const uvcpp_json message = display_change_json(
            display, current.width, current.height, current.scale,
            current.primary, all, "switch");
        for (const session_info& s : sessions) {
          if (!s.authenticated) continue;
          const uint32_t id = s.id;
          app_.post([registry = registry_, id, message] {
            const auto live = registry->find(id);
            if (!live) return;
            const std::shared_ptr<session_transport> transport =
                live->transport.lock();
            if (!transport) return;
            send_json(transport.get(), message);
          });
        }
      }
    }
    // A snapshot timestamp can be newer than `now`: a message that arrived
    // while this tick was being assembled updates last_seen_ms past the value
    // read at the top of the loop. Unsigned subtraction then wraps to ~2^64
    // and every "older than N ms" test fires. That is what closed healthy
    // sessions with a bogus `1001: idle timeout` every few seconds.
    const auto elapsed_since = [now](uint64_t then) -> uint64_t {
      return now > then ? now - then : 0;
    };
    for (const session_info& s : sessions) {
      if (!s.authenticated) {
        // A pending approval is a deliberate wait, not a stuck client.
        const uint64_t limit = s.awaiting_approval
                                   ? 120000
                                   : static_cast<uint64_t>(
                                         options_.hello_timeout_ms);
        if (elapsed_since(s.connected_ms) > limit) {
          const uint32_t id = s.id;
          app_.post([registry = registry_, id] {
            const auto live = registry->find(id);
            if (!live) return;
            // Remove before closing so a recycled transport cannot be closed
            // again by the next supervisor tick.
            registry->remove(id);
            live->push_enabled = false;
            const std::shared_ptr<session_transport> transport =
                live->transport.lock();
            live->transport.reset();
            if (transport) {
              transport->close(transport_close::policy, "hello timeout");
            }
          });
        }
        continue;
      }

      if (elapsed_since(s.last_ping_ms) >=
          static_cast<uint64_t>(options_.heartbeat_ms)) {
        const uint32_t id = s.id;
        app_.post([registry = registry_, id] {
          const auto live = registry->find(id);
          if (!live || !live->authenticated) return;
          const std::shared_ptr<session_transport> transport =
              live->transport.lock();
          if (!transport) return;
          uvcpp_json j;
          j["type"] = "ping";
          j["t"] = now_ms();
          send_json(transport.get(), j);
          live->last_ping_ms = now_ms();
        });
      }

      if (!s.awaiting_approval &&
          elapsed_since(s.last_seen_ms) >
              static_cast<uint64_t>(options_.idle_close_ms)) {
        if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
          std::fprintf(stderr,
                       "host: idle close id=%u now=%llu last_seen=%llu "
                       "idle_ms=%d\n",
                       s.id, static_cast<unsigned long long>(now),
                       static_cast<unsigned long long>(s.last_seen_ms),
                       options_.idle_close_ms);
        }
        const uint32_t id = s.id;
        app_.post([registry = registry_, id] {
          const auto live = registry->find(id);
          if (!live) return;
          // Drop the record first: libuvcpp may recycle the connection object
          // for a later handshake, and a stale close would hit the new peer.
          registry->remove(id);
          live->push_enabled = false;
          const std::shared_ptr<session_transport> transport =
              live->transport.lock();
          live->transport.reset();
          if (transport) {
            transport->close(transport_close::going_away, "idle timeout");
          }
        });
      }
    }
  }
}

}  // namespace molink
