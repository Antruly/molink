#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

// libdbus type; forward-declared so the header stays usable without the
// D-Bus development headers.
typedef struct DBusConnection DBusConnection;

namespace molink::wayland {

/// One PipeWire stream the portal granted.
///
/// `width`/`height` are the pixel size reported by the portal; the logical
/// size is what absolute pointer coordinates are relative to. With a scale of
/// 1 (the common case) they are equal; a fractional-scale session reports the
/// smaller logical size separately and it must be used for input.
struct portal_stream {
  uint32_t node_id = 0;
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  int logical_width = 0;
  int logical_height = 0;
  uint32_t source_type = 0;
  std::string mapping_id;
};

/// The xdg-desktop-portal session shared by the screen capture and the input
/// injector.
///
/// One portal session is started for both jobs (RemoteDesktop screen cast
/// integration), so the user sees a single "share your screen / allow remote
/// control" dialog instead of two. The session must stay alive for the whole
/// process: closing it ends both the PipeWire stream and input injection.
///
/// Thread-safe: capture starts it from its own thread and the session thread
/// calls the Notify* methods. One mutex serialises the D-Bus calls.
class portal {
 public:
  /// One entry in a portal options vardict. Public because the request helper
  /// is a free function; it is not part of the public API.
  struct call_option {
    enum class kind { string, uint32, boolean } type = kind::string;
    std::string key;
    std::string text;
    uint32_t number = 0;
    bool flag = false;

    static call_option text_option(std::string key, std::string value);
    static call_option number_option(std::string key, uint32_t value);
    static call_option bool_option(std::string key, bool value);
  };

  /// Parsed Request::Response payload. Public for the same reason.
  struct response {
    uint32_t code = 2;
    uint32_t devices = 0;
    std::string session_handle;
    std::vector<portal_stream> streams;
    std::string restore_token;
    bool clipboard_enabled = false;
    bool ready = false;
  };

  static portal& instance();

  portal(const portal&) = delete;
  portal& operator=(const portal&) = delete;

  /// Creates and starts the portal session if it is not running. Blocks until
  /// the user answers the portal dialog, or the deadline expires. Safe to call
  /// from several threads; only the first one does the work.
  bool start(std::string& err);
  /// Whether SelectSources asks the portal to composite the pointer into the
  /// stream. Must be set before start(); the session keeps the choice.
  void set_embed_cursor(bool embed) { embed_cursor_ = embed; }
  /// What SelectSources actually negotiated: false when the portal accepted
  /// only a hidden cursor or when both cursor modes were rejected and the
  /// session continued without one.
  bool embedded_cursor() const;
  /// Why a session that did start is degraded (currently only the omitted
  /// cursor-mode fallback). Empty for a normal start.
  std::string startup_note() const;
  bool started() const;
  void stop();
  /// Aborts a start() that is waiting for the user to answer the dialog, so
  /// shutdown does not block for the whole timeout.
  void cancel();

  /// Streams the user granted. Empty before start().
  std::vector<portal_stream> streams() const;

  /// A duplicate of the PipeWire remote fd, for pw_context_connect_fd(). The
  /// caller owns the descriptor. -1 and an error when the session is not
  /// started.
  int open_pipewire_remote(std::string& err);

  /// Absolute pointer position, in the stream's logical coordinate space.
  bool pointer_absolute(const portal_stream& stream, double x, double y);
  /// Linux evdev button code (BTN_LEFT = 272).
  bool pointer_button(int evdev_button, bool down);
  /// Scroll steps: axis 0 vertical, 1 horizontal.
  bool pointer_axis(int axis, int steps);
  /// Linux evdev keycode (KEY_A = 30), not the X11 keycode.
  bool keyboard_keycode(uint32_t evdev_keycode, bool down);
  /// X11-style keysym; used for composed text.
  bool keyboard_keysym(uint32_t keysym, bool down);

  bool input_available() const;
  /// What the user granted in the dialog. Input methods the session did not
  /// grant are rejected locally instead of being silently dropped by the
  /// portal.
  bool has_pointer() const;
  bool has_keyboard() const;
  std::string restore_token() const;

 private:
  portal();
  ~portal();

  bool create_session(std::string& err);
  bool select_devices(std::string& err);
  bool select_sources(std::string& err);
  bool start_session(std::string& err);
  bool invoke_request(const char* interface_name, const char* member,
                      const std::vector<call_option>& options, response& out,
                      std::string& err, bool with_session = true,
                      const char* parent_window = nullptr);
  bool open_bus(std::string& err);
  void load_restore_token();
  void save_restore_token(const std::string& token);
  std::string next_token();
  std::string request_path(const std::string& token);
  void log(const char* what, const std::string& detail) const;

  mutable std::mutex mutex_;
  DBusConnection* bus_ = nullptr;
  std::string unique_name_;
  std::string session_path_;
  std::string restore_token_;
  std::vector<portal_stream> streams_;
  int pipewire_fd_ = -1;
  uint32_t devices_ = 0;
  unsigned request_serial_ = 0;
  bool started_ = false;
  /// SelectSources cursor_mode, chosen before start().
  bool embed_cursor_ = true;
  /// Degraded-start reason (set when both cursor modes were rejected and
  /// SelectSources succeeded without a cursor_mode).
  std::string startup_note_;
  bool attempted_ = false;
  std::atomic<bool> cancel_requested_{false};
  std::string last_error_;
};

}  // namespace molink::wayland
