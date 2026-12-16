#include "wayland/portal.h"

#if MOLINK_HAVE_WAYLAND

#include <dbus/dbus.h>

#if MOLINK_HAVE_X11
#include <X11/Xlib.h>
#endif

#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <sys/stat.h>
#include <unistd.h>

#include "identity.h"
#include "platform/x11_threads.h"
#include "platform/x11_ledger.h"

namespace molink::wayland {
namespace {

constexpr const char* kPortalName = "org.freedesktop.portal.Desktop";
constexpr const char* kPortalPath = "/org/freedesktop/portal/desktop";
constexpr const char* kRemoteDesktopIface =
    "org.freedesktop.portal.RemoteDesktop";
constexpr const char* kScreenCastIface = "org.freedesktop.portal.ScreenCast";
constexpr const char* kRequestIface = "org.freedesktop.portal.Request";
constexpr const char* kSessionIface = "org.freedesktop.portal.Session";

constexpr uint32_t kDeviceKeyboard = 1u << 0;
constexpr uint32_t kDevicePointer = 1u << 1;
constexpr uint32_t kSourceMonitor = 1u << 0;
constexpr uint32_t kCursorHidden = 1u << 0;
constexpr uint32_t kCursorEmbedded = 1u << 1;
constexpr uint32_t kPersistPersistent = 2u;

uint64_t monotonic_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}

uint64_t request_timeout_ms() {
  const char* value = std::getenv("MOLINK_WAYLAND_TIMEOUT_MS");
  if (value != nullptr) {
    const long parsed = std::strtol(value, nullptr, 10);
    if (parsed >= 1000 && parsed <= 600000) {
      return static_cast<uint64_t>(parsed);
    }
  }
  // The Start dialog waits for the user; a real answer is a click away. The
  // deadline only exists so a portal that never answers cannot hang startup.
  return 90000;
}

bool append_options(DBusMessageIter* parent,
                    const std::vector<portal::call_option>& options) {
  DBusMessageIter array;
  if (!dbus_message_iter_open_container(parent, DBUS_TYPE_ARRAY, "{sv}",
                                        &array)) {
    return false;
  }
  for (const auto& option : options) {
    DBusMessageIter entry;
    if (!dbus_message_iter_open_container(&array, DBUS_TYPE_DICT_ENTRY, nullptr,
                                          &entry)) {
      return false;
    }
    const char* key = option.key.c_str();
    if (!dbus_message_iter_append_basic(&entry, DBUS_TYPE_STRING, &key)) {
      return false;
    }
    const char* signature = "s";
    if (option.type == portal::call_option::kind::uint32) signature = "u";
    else if (option.type == portal::call_option::kind::boolean) signature = "b";
    DBusMessageIter variant;
    if (!dbus_message_iter_open_container(&entry, DBUS_TYPE_VARIANT, signature,
                                          &variant)) {
      return false;
    }
    bool ok = false;
    if (option.type == portal::call_option::kind::string) {
      const char* value = option.text.c_str();
      ok = dbus_message_iter_append_basic(&variant, DBUS_TYPE_STRING, &value);
    } else if (option.type == portal::call_option::kind::uint32) {
      dbus_uint32_t value = option.number;
      ok = dbus_message_iter_append_basic(&variant, DBUS_TYPE_UINT32, &value);
    } else {
      dbus_bool_t value = option.flag ? TRUE : FALSE;
      ok = dbus_message_iter_append_basic(&variant, DBUS_TYPE_BOOLEAN, &value);
    }
    if (!ok || !dbus_message_iter_close_container(&entry, &variant) ||
        !dbus_message_iter_close_container(&array, &entry)) {
      return false;
    }
  }
  return dbus_message_iter_close_container(parent, &array);
}

bool read_pair(DBusMessageIter* variant, int& first, int& second) {
  if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_STRUCT) return false;
  DBusMessageIter structure;
  dbus_message_iter_recurse(variant, &structure);
  dbus_int32_t a = 0;
  dbus_int32_t b = 0;
  if (dbus_message_iter_get_arg_type(&structure) != DBUS_TYPE_INT32) return false;
  dbus_message_iter_get_basic(&structure, &a);
  if (!dbus_message_iter_next(&structure) ||
      dbus_message_iter_get_arg_type(&structure) != DBUS_TYPE_INT32) {
    return false;
  }
  dbus_message_iter_get_basic(&structure, &b);
  first = a;
  second = b;
  return true;
}

/// Parses `a(ua{sv})`; the iterator points at the array (inside the variant).
bool parse_streams(DBusMessageIter* variant,
                   std::vector<portal_stream>& streams) {
  if (dbus_message_iter_get_arg_type(variant) != DBUS_TYPE_ARRAY) return false;
  DBusMessageIter array;
  dbus_message_iter_recurse(variant, &array);
  while (dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_STRUCT) {
    DBusMessageIter structure;
    dbus_message_iter_recurse(&array, &structure);
    portal_stream stream;
    if (dbus_message_iter_get_arg_type(&structure) != DBUS_TYPE_UINT32) {
      return false;
    }
    dbus_message_iter_get_basic(&structure, &stream.node_id);
    if (!dbus_message_iter_next(&structure) ||
        dbus_message_iter_get_arg_type(&structure) != DBUS_TYPE_ARRAY) {
      return false;
    }
    DBusMessageIter dictionary;
    dbus_message_iter_recurse(&structure, &dictionary);
    while (dbus_message_iter_get_arg_type(&dictionary) ==
           DBUS_TYPE_DICT_ENTRY) {
      DBusMessageIter entry;
      dbus_message_iter_recurse(&dictionary, &entry);
      const char* key = nullptr;
      if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING) break;
      dbus_message_iter_get_basic(&entry, &key);
      if (!dbus_message_iter_next(&entry)) break;
      DBusMessageIter value;
      dbus_message_iter_recurse(&entry, &value);
      const std::string name = key != nullptr ? key : "";
      if (name == "position") {
        int x = 0;
        int y = 0;
        if (read_pair(&value, x, y)) {
          stream.x = x;
          stream.y = y;
        }
      } else if (name == "size") {
        int w = 0;
        int h = 0;
        if (read_pair(&value, w, h)) {
          stream.width = w;
          stream.height = h;
        }
      } else if (name == "logical_size") {
        int w = 0;
        int h = 0;
        if (read_pair(&value, w, h)) {
          stream.logical_width = w;
          stream.logical_height = h;
        }
      } else if (name == "source_type") {
        if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
          dbus_message_iter_get_basic(&value, &stream.source_type);
        }
      } else if (name == "mapping_id") {
        const char* text = nullptr;
        if (dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
          dbus_message_iter_get_basic(&value, &text);
          if (text != nullptr) stream.mapping_id = text;
        }
      }
      if (!dbus_message_iter_next(&dictionary)) break;
    }
    if (stream.logical_width <= 0 || stream.logical_height <= 0) {
      stream.logical_width = stream.width;
      stream.logical_height = stream.height;
    }
    if (stream.width > 0 && stream.height > 0) {
      streams.push_back(std::move(stream));
    }
    if (!dbus_message_iter_next(&array)) break;
  }
  return true;
}

bool parse_results(DBusMessage* message, portal::response& out) {
  DBusMessageIter iterator;
  if (!dbus_message_iter_init(message, &iterator)) return false;
  if (dbus_message_iter_get_arg_type(&iterator) != DBUS_TYPE_UINT32) {
    return false;
  }
  dbus_message_iter_get_basic(&iterator, &out.code);
  if (!dbus_message_iter_next(&iterator) ||
      dbus_message_iter_get_arg_type(&iterator) != DBUS_TYPE_ARRAY) {
    return true;  // an empty result set is valid
  }
  DBusMessageIter dictionary;
  dbus_message_iter_recurse(&iterator, &dictionary);
  while (dbus_message_iter_get_arg_type(&dictionary) == DBUS_TYPE_DICT_ENTRY) {
    DBusMessageIter entry;
    dbus_message_iter_recurse(&dictionary, &entry);
    const char* key = nullptr;
    if (dbus_message_iter_get_arg_type(&entry) != DBUS_TYPE_STRING) break;
    dbus_message_iter_get_basic(&entry, &key);
    if (!dbus_message_iter_next(&entry)) break;
    const std::string name = key != nullptr ? key : "";
    DBusMessageIter value;
    dbus_message_iter_recurse(&entry, &value);
    if (name == "devices" &&
        dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_UINT32) {
      dbus_message_iter_get_basic(&value, &out.devices);
    } else if (name == "session_handle" &&
               dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
      const char* text = nullptr;
      dbus_message_iter_get_basic(&value, &text);
      if (text != nullptr) out.session_handle = text;
    } else if (name == "restore_token" &&
               dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_STRING) {
      const char* text = nullptr;
      dbus_message_iter_get_basic(&value, &text);
      if (text != nullptr) out.restore_token = text;
    } else if (name == "clipboard_enabled" &&
               dbus_message_iter_get_arg_type(&value) == DBUS_TYPE_BOOLEAN) {
      dbus_bool_t enabled = FALSE;
      dbus_message_iter_get_basic(&value, &enabled);
      out.clipboard_enabled = enabled != FALSE;
    } else if (name == "streams") {
      parse_streams(&value, out.streams);
    }
    if (!dbus_message_iter_next(&dictionary)) break;
  }
  return true;
}

uint32_t stream_logical_width(const portal_stream& stream) {
  return static_cast<uint32_t>(
      stream.logical_width > 0 ? stream.logical_width : stream.width);
}

uint32_t stream_logical_height(const portal_stream& stream) {
  return static_cast<uint32_t>(
      stream.logical_height > 0 ? stream.logical_height : stream.height);
}

/// GNOME's portal dialog is a transient window; with no parent it is created
/// but never mapped (the compositor has nothing to attach it to), so the user
/// never gets a chance to answer. A tiny XWayland window gives the portal a
/// real parent handle without a GTK dependency. It exists only while Start
/// waits for the answer.
#if MOLINK_HAVE_X11
struct x11_parent {
  Display* display = nullptr;
  Window window = 0;
};

x11_parent& parent_holder() {
  static x11_parent holder;
  return holder;
}
#endif

std::string create_x11_parent() {
#if MOLINK_HAVE_X11
  x11_parent& holder = parent_holder();
  if (holder.display != nullptr && holder.window != 0) {
    char buffer[48];
    std::snprintf(buffer, sizeof(buffer), "x11:0x%lx",
                  static_cast<unsigned long>(holder.window));
    return buffer;
  }
  // A Wayland session still opens this X connection for the portal parent
  // window, and capture/input run on their own threads; lock Xlib first, then
  // hold the process-wide call lock for every request on it (issue #628).
  platform::x11_init_threads();
  platform::x11_call_guard xlib;
  Display* display = XOpenDisplay(nullptr);
  if (display == nullptr) return "";
  holder.display = display;
  platform::x11_note_display("portal", display);
  const Window root = DefaultRootWindow(display);
  XSetWindowAttributes attributes;
  std::memset(&attributes, 0, sizeof(attributes));
  attributes.background_pixel = BlackPixel(display, DefaultScreen(display));
  attributes.event_mask = 0;
  holder.window = XCreateWindow(
      display, root, 0, 0, 16, 16, 0, CopyFromParent, InputOutput,
      CopyFromParent, CWBackPixel | CWEventMask, &attributes);
  if (holder.window == 0) return "";
  XStoreName(display, holder.window, "moLink");
  XMapWindow(display, holder.window);
  XFlush(display);
  char buffer[48];
  std::snprintf(buffer, sizeof(buffer), "x11:0x%lx",
                static_cast<unsigned long>(holder.window));
  return buffer;
#else
  return "";
#endif
}

void destroy_x11_parent() {
#if MOLINK_HAVE_X11
  x11_parent& holder = parent_holder();
  if (holder.display != nullptr) {
    platform::x11_call_guard xlib;
    if (holder.window != 0) XDestroyWindow(holder.display, holder.window);
    platform::x11_forget_display(holder.display);
    XCloseDisplay(holder.display);
    holder.display = nullptr;
    holder.window = 0;
  }
#endif
}

/// Sends one Notify* call without waiting for a reply. Input has hundreds of
/// events per second during a drag; a round trip per event would put D-Bus
/// dispatch into the input path.
bool send_notify(DBusConnection* connection, const char* member,
                 const std::string& session_path,
                 const std::function<void(DBusMessageIter*)>& append_args) {
  DBusMessage* message = dbus_message_new_method_call(
      kPortalName, kPortalPath, kRemoteDesktopIface, member);
  if (message == nullptr) return false;
  DBusMessageIter iterator;
  dbus_message_iter_init_append(message, &iterator);
  const char* session = session_path.c_str();
  bool ok = dbus_message_iter_append_basic(&iterator, DBUS_TYPE_OBJECT_PATH,
                                           &session);
  ok = ok && append_options(&iterator, {});
  if (ok && append_args) {
    append_args(&iterator);
    ok = true;
  }
  if (ok) {
    dbus_message_set_no_reply(message, TRUE);
    dbus_uint32_t serial = 0;
    ok = dbus_connection_send(connection, message, &serial) != FALSE;
    if (ok) dbus_connection_flush(connection);
  }
  dbus_message_unref(message);
  return ok;
}

}  // namespace

portal::call_option portal::call_option::text_option(std::string key,
                                                     std::string value) {
  call_option option;
  option.type = kind::string;
  option.key = std::move(key);
  option.text = std::move(value);
  return option;
}

portal::call_option portal::call_option::number_option(std::string key,
                                                       uint32_t value) {
  call_option option;
  option.type = kind::uint32;
  option.key = std::move(key);
  option.number = value;
  return option;
}

portal::call_option portal::call_option::bool_option(std::string key,
                                                     bool value) {
  call_option option;
  option.type = kind::boolean;
  option.key = std::move(key);
  option.flag = value;
  return option;
}

portal& portal::instance() {
  static portal shared;
  return shared;
}

portal::portal() = default;

portal::~portal() {
  stop();
}

void portal::log(const char* what, const std::string& detail) const {
  std::fprintf(stderr, "molink portal: %s%s%s\n", what,
               detail.empty() ? "" : ": ", detail.c_str());
}

bool portal::open_bus(std::string& err) {
  if (bus_ != nullptr) return true;
  dbus_threads_init_default();
  DBusError dbus_error;
  dbus_error_init(&dbus_error);
  DBusConnection* connection = dbus_bus_get(DBUS_BUS_SESSION, &dbus_error);
  if (connection == nullptr) {
    err = std::string("cannot connect to the user bus: ") +
          (dbus_error_is_set(&dbus_error) && dbus_error.message != nullptr
               ? dbus_error.message
               : "unknown error");
    dbus_error_free(&dbus_error);
    return false;
  }
  // The connection is shared; a disconnect must not kill it under the other
  // libdbus users in this process.
  dbus_connection_set_exit_on_disconnect(connection, FALSE);
  bus_ = connection;
  const char* name = dbus_bus_get_unique_name(connection);
  unique_name_ = name != nullptr ? name : "";
  if (!unique_name_.empty() && unique_name_[0] == ':') {
    unique_name_.erase(0, 1);
  }
  for (char& c : unique_name_) {
    if (c == '.') c = '_';
  }
  return true;
}

std::string portal::next_token() {
  ++request_serial_;
  return "molink" + std::to_string(::getpid()) + "_" +
         std::to_string(request_serial_);
}

std::string portal::request_path(const std::string& token) {
  return std::string("/org/freedesktop/portal/desktop/request/") +
         unique_name_ + "/" + token;
}

bool portal::started() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_;
}

bool portal::embedded_cursor() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return embed_cursor_;
}

std::string portal::startup_note() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return startup_note_;
}

bool portal::input_available() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_ && (devices_ & (kDeviceKeyboard | kDevicePointer)) != 0;
}

bool portal::has_pointer() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_ && (devices_ & kDevicePointer) != 0;
}

bool portal::has_keyboard() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return started_ && (devices_ & kDeviceKeyboard) != 0;
}

std::vector<portal_stream> portal::streams() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return streams_;
}

std::string portal::restore_token() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return restore_token_;
}

void portal::load_restore_token() {
  const std::string directory = config_directory();
  if (directory.empty()) return;
  std::ifstream file(directory + "/wayland-portal.token", std::ios::binary);
  if (!file) return;
  std::string token((std::istreambuf_iterator<char>(file)),
                    std::istreambuf_iterator<char>());
  while (!token.empty() && (token.back() == '\n' || token.back() == '\r' ||
                            token.back() == ' ')) {
    token.pop_back();
  }
  if (!token.empty()) restore_token_ = token;
}

void portal::save_restore_token(const std::string& token) {
  if (token.empty()) return;
  const std::string directory = config_directory();
  if (directory.empty()) return;
  const std::string path = directory + "/wayland-portal.token";
  const std::string temporary = path + ".tmp";
  {
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    if (!file) return;
    file << token;
    if (!file) return;
  }
  ::chmod(temporary.c_str(), 0600);
  ::rename(temporary.c_str(), path.c_str());
}

bool portal::invoke_request(const char* interface_name, const char* member,
                            const std::vector<call_option>& options,
                            response& out, std::string& err, bool with_session,
                            const char* parent_window) {
  const std::string token = next_token();
  const std::string predicted = request_path(token);
  DBusError dbus_error;
  dbus_error_init(&dbus_error);
  const std::string rule =
      std::string("type='signal',sender='") + kPortalName + "',interface='" +
      kRequestIface + "',member='Response',path='" + predicted + "'";
  dbus_bus_add_match(bus_, rule.c_str(), &dbus_error);
  if (dbus_error_is_set(&dbus_error)) {
    err = std::string(member) + ": cannot watch the portal response: " +
          (dbus_error.message != nullptr ? dbus_error.message : "unknown");
    dbus_error_free(&dbus_error);
    return false;
  }

  DBusMessage* call = dbus_message_new_method_call(
      kPortalName, kPortalPath, interface_name, member);
  if (call == nullptr) {
    err = std::string(member) + ": cannot build the method call";
    return false;
  }
  DBusMessageIter iterator;
  dbus_message_iter_init_append(call, &iterator);
  bool ok = true;
  if (with_session) {
    const char* session = session_path_.c_str();
    ok = dbus_message_iter_append_basic(&iterator, DBUS_TYPE_OBJECT_PATH,
                                        &session);
  }
  if (ok && parent_window != nullptr) {
    const char* parent = parent_window;
    ok = dbus_message_iter_append_basic(&iterator, DBUS_TYPE_STRING, &parent);
  }
  std::vector<call_option> all;
  all.push_back(call_option::text_option("handle_token", token));
  for (const auto& option : options) all.push_back(option);
  ok = ok && append_options(&iterator, all);

  DBusMessage* reply = nullptr;
  if (ok) {
    reply = dbus_connection_send_with_reply_and_block(bus_, call, 30000,
                                                      &dbus_error);
    if (reply == nullptr) {
      err = std::string(member) + " failed: " +
            (dbus_error_is_set(&dbus_error) && dbus_error.message != nullptr
                 ? dbus_error.message
                 : "no reply");
      ok = false;
    }
  } else {
    err = std::string(member) + ": cannot build the method call";
    ok = false;
  }
  dbus_message_unref(call);
  dbus_error_free(&dbus_error);

  std::string watched = predicted;
  if (ok) {
    const char* handle = nullptr;
    if (dbus_message_get_args(reply, nullptr, DBUS_TYPE_OBJECT_PATH, &handle,
                              DBUS_TYPE_INVALID) &&
        handle != nullptr && *handle != '\0' && watched != handle) {
      // A portal that ignores handle_token names the request itself.
      watched = handle;
      const std::string late_rule =
          std::string("type='signal',sender='") + kPortalName +
          "',interface='" + kRequestIface + "',member='Response',path='" +
          watched + "'";
      dbus_bus_add_match(bus_, late_rule.c_str(), nullptr);
    }
    dbus_message_unref(reply);
  }

  const uint64_t deadline = monotonic_ms() + request_timeout_ms();
  while (ok && !out.ready && !cancel_requested_.load() &&
         monotonic_ms() < deadline) {
    if (!dbus_connection_read_write(bus_, 100)) {
      err = "the portal bus connection closed";
      ok = false;
      break;
    }
    DBusMessage* message = nullptr;
    while ((message = dbus_connection_pop_message(bus_)) != nullptr) {
      const char* path = dbus_message_get_path(message);
      if (!out.ready &&
          dbus_message_is_signal(message, kRequestIface, "Response") &&
          path != nullptr && watched == path) {
        DBusMessageIter response_iterator;
        if (dbus_message_iter_init(message, &response_iterator) &&
            dbus_message_iter_get_arg_type(&response_iterator) ==
                DBUS_TYPE_UINT32) {
          dbus_message_iter_get_basic(&response_iterator, &out.code);
          if (out.code == 0) parse_results(message, out);
          out.ready = true;
        }
      }
      dbus_message_unref(message);
    }
  }
  dbus_bus_remove_match(bus_, rule.c_str(), nullptr);
  if (ok && watched != predicted) {
    const std::string late_rule =
        std::string("type='signal',sender='") + kPortalName + "',interface='" +
        kRequestIface + "',member='Response',path='" + watched + "'";
    dbus_bus_remove_match(bus_, late_rule.c_str(), nullptr);
  }
  if (!ok) return false;
  if (!out.ready) {
    err = cancel_requested_.load()
              ? std::string(member) + " was cancelled"
              : std::string(member) + " timed out waiting for the portal dialog";
    return false;
  }
  if (out.code != 0) {
    err = out.code == 1 ? "the request was cancelled by the user"
                        : "the portal rejected the request";
    return false;
  }
  return true;
}

bool portal::create_session(std::string& err) {
  // CreateSession is asynchronous like the other portal calls: the reply is a
  // Request path, and the session handle arrives in its Response signal.
  // session_handle_token is mandatory; without it the portal aborts on an
  // assertion instead of rejecting the call.
  //
  // A rejection here is usually not about this call: the caller's previous
  // session is still registered with the portal (a core that was killed or
  // crashed never gets to Close it), and GNOME answers `the portal rejected
  // the request` for every new CreateSession until that stale session goes
  // away. Retrying once with a fresh token covers the case where the portal
  // only needs a moment to reap the dead caller; when it does not, the error
  // says so, because falling back to XWayland silently leaves the viewer with
  // an empty picture and no hint about why.
  std::string first_error;
  for (int attempt = 0; attempt < 2; ++attempt) {
    const std::string token = next_token();
    const std::vector<call_option> options = {
        call_option::text_option("session_handle_token", token + "s"),
    };
    response result;
    if (invoke_request(kRemoteDesktopIface, "CreateSession", options, result,
                       err, /*with_session=*/false)) {
      if (!result.session_handle.empty()) {
        session_path_ = result.session_handle;
        return true;
      }
      err = "CreateSession returned no session handle";
    }
    if (attempt == 0) {
      first_error = err;
      err.clear();
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
  }
  if (!first_error.empty()) {
    err = first_error +
          "（若持续失败：上一个 moLink 的门户会话未释放，"
          "执行 systemctl --user restart xdg-desktop-portal-gnome 后重启 moLink）";
  }
  return false;
}

bool portal::select_devices(std::string& err) {
  std::vector<call_option> options;
  options.push_back(
      call_option::number_option("types", kDeviceKeyboard | kDevicePointer));
  options.push_back(
      call_option::number_option("persist_mode", kPersistPersistent));
  if (!restore_token_.empty()) {
    options.push_back(call_option::text_option("restore_token", restore_token_));
  }
  response result;
  if (!invoke_request(kRemoteDesktopIface, "SelectDevices", options, result,
                      err)) {
    return false;
  }
  if (!result.restore_token.empty()) restore_token_ = result.restore_token;
  return true;
}

bool portal::select_sources(std::string& err) {
  const auto build_options = [](bool include_cursor, uint32_t cursor_mode) {
    std::vector<call_option> options;
    options.push_back(call_option::number_option("types", kSourceMonitor));
    options.push_back(call_option::bool_option("multiple", false));
    if (include_cursor) {
      options.push_back(
          call_option::number_option("cursor_mode", cursor_mode));
    }
    return options;
  };
  const auto try_sources = [&](bool include_cursor, uint32_t cursor_mode,
                               response& result) {
    return invoke_request(kScreenCastIface, "SelectSources",
                          build_options(include_cursor, cursor_mode), result,
                          err);
  };

  const uint32_t preferred = embed_cursor_ ? kCursorEmbedded : kCursorHidden;
  response result;
  if (try_sources(true, preferred, result)) {
    if (!result.restore_token.empty()) restore_token_ = result.restore_token;
    err.clear();
    return true;
  }
  // GNOME's portal implements EMBEDDED (2) and METADATA (4) but rejects HIDDEN
  // (1) with "Unavailable cursor mode 1". That used to abort the whole portal
  // session and fall back to XWayland, which on a native Wayland desktop
  // captures nothing - the viewer gets frames of an empty screen. Try the
  // other explicit mode before giving up: an accepted mode still produces a
  // cursor (embedded or hidden) and keeps the session on the portal.
  const std::string first_error = err;
  const uint32_t alternate = embed_cursor_ ? kCursorHidden : kCursorEmbedded;
  response retry_result;
  if (try_sources(true, alternate, retry_result)) {
    embed_cursor_ = alternate == kCursorEmbedded;
    if (!retry_result.restore_token.empty()) {
      restore_token_ = retry_result.restore_token;
    }
    err.clear();
    return true;
  }
  const std::string both_errors =
      first_error + "；cursor mode " + std::to_string(alternate) +
      " 也不可用: " + err;

  // Some portal frontends reject every explicit cursor_mode after their
  // backend was restarted: xdg-desktop-portal 1.21.1 then reports
  // AvailableCursorModes=0 while the GNOME backend reports 7, so both modes
  // fail with "Unavailable cursor mode N", yet SelectSources without
  // cursor_mode succeeds. Continue on the portal with the cursor omitted (the
  // stream then has no pointer) instead of falling back to XWayland, which on
  // a native Wayland desktop captures nothing.
  response fallback_result;
  if (try_sources(false, 0, fallback_result)) {
    embed_cursor_ = false;
    startup_note_ = "cursor mode unavailable; continuing without cursor";
    log("cursor mode unavailable, continuing without cursor", both_errors);
    if (!fallback_result.restore_token.empty()) {
      restore_token_ = fallback_result.restore_token;
    }
    err.clear();
    return true;
  }
  const std::string omitted_error = err;
  err = "cursor mode unavailable: " + both_errors +
        "；omitting cursor_mode failed: " + omitted_error;
  return false;
}

bool portal::start_session(std::string& err) {
  response result;
  // Start(session, parent_window, options). GNOME only maps its dialog when
  // the caller supplies a parent handle; a windowless process therefore gets
  // no dialog at all and the request would time out. A tiny XWayland window is
  // created for the duration of the dialog and removed afterwards.
  const std::string parent_handle = create_x11_parent();
  // Start always carries the parent_window string, even when it is empty: a
  // missing argument changes the message signature and D-Bus rejects it.
  const bool ok = invoke_request(
      kRemoteDesktopIface, "Start", {}, result, err, /*with_session=*/true,
      parent_handle.c_str());
  destroy_x11_parent();
  if (!ok) return false;
  if (result.streams.empty()) {
    err = "the portal granted no screen stream";
    return false;
  }
  devices_ = result.devices;
  streams_ = std::move(result.streams);
  if (devices_ != 0) {
    if (!result.restore_token.empty()) restore_token_ = result.restore_token;
    save_restore_token(restore_token_);
  } else {
    // The user shared the screen but not remote control. Keeping this token
    // would restore the same input-less session forever, with no dialog to
    // correct it; drop it so the next start asks again.
    restore_token_.clear();
    const std::string directory = config_directory();
    if (!directory.empty()) {
      ::remove((directory + "/wayland-portal.token").c_str());
    }
  }
  return true;
}

bool portal::start(std::string& err) {
  cancel_requested_.store(false);
  std::lock_guard<std::mutex> lock(mutex_);
  if (started_) return true;
  startup_note_.clear();
  // A denial is not retried on every session: the user said no. A later core
  // start tries again. `attempted_` also stops two threads from stacking two
  // dialogs when capture and input start together.
  if (attempted_) {
    err = last_error_.empty() ? "the portal session is not available"
                              : last_error_;
    return false;
  }
  attempted_ = true;
  if (!open_bus(err)) {
    last_error_ = err;
    return false;
  }
  load_restore_token();
  // Name the failing step: every portal request reports a bare "the portal
  // rejected the request" when the Response code is not zero, which made the
  // unattended fallback impossible to diagnose from the log alone.
  const char* step = "CreateSession";
  bool ok = create_session(err);
  if (ok) step = "SelectDevices", ok = select_devices(err);
  if (ok) step = "SelectSources", ok = select_sources(err);
  if (ok) step = "Start", ok = start_session(err);
  if (!ok) err = std::string(step) + " failed: " + err;
  if (!ok) {
    last_error_ = err;
    log("session start failed", err);
    if (!session_path_.empty()) {
      DBusMessage* call = dbus_message_new_method_call(
          kPortalName, session_path_.c_str(), kSessionIface, "Close");
      if (call != nullptr) {
        dbus_connection_send(bus_, call, nullptr);
        dbus_message_unref(call);
      }
    }
    return false;
  }
  started_ = true;
  last_error_.clear();
  log("session started",
      "streams=" + std::to_string(streams_.size()) + " devices=" +
          std::to_string(devices_));
  if (devices_ == 0) {
    log("warning", "the portal granted no keyboard or pointer devices; enable "
                   "remote control in the sharing dialog");
  }
  return true;
}

void portal::cancel() {
  // Deliberately lock-free: start() holds the portal mutex while it waits for
  // the dialog, and shutdown must be able to interrupt that wait.
  cancel_requested_.store(true);
}

void portal::stop() {
  cancel_requested_.store(true);
  std::lock_guard<std::mutex> lock(mutex_);
  if (bus_ != nullptr && !session_path_.empty()) {
    DBusMessage* call = dbus_message_new_method_call(
        kPortalName, session_path_.c_str(), kSessionIface, "Close");
    if (call != nullptr) {
      dbus_connection_send(bus_, call, nullptr);
      dbus_message_unref(call);
    }
  }
  if (pipewire_fd_ >= 0) {
    ::close(pipewire_fd_);
    pipewire_fd_ = -1;
  }
  if (bus_ != nullptr) {
    dbus_connection_flush(bus_);
    // Shared connection: unref so libdbus can keep it for other users.
    dbus_connection_unref(bus_);
    bus_ = nullptr;
  }
  started_ = false;
  attempted_ = false;
  streams_.clear();
  session_path_.clear();
  devices_ = 0;
  startup_note_.clear();
}

int portal::open_pipewire_remote(std::string& err) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) {
    err = "the portal session is not started";
    return -1;
  }
  if (pipewire_fd_ >= 0) return ::dup(pipewire_fd_);
  DBusMessage* message = dbus_message_new_method_call(
      kPortalName, kPortalPath, kScreenCastIface, "OpenPipeWireRemote");
  if (message == nullptr) {
    err = "OpenPipeWireRemote: cannot build the method call";
    return -1;
  }
  DBusMessageIter iterator;
  dbus_message_iter_init_append(message, &iterator);
  const char* session = session_path_.c_str();
  bool ok = dbus_message_iter_append_basic(&iterator, DBUS_TYPE_OBJECT_PATH,
                                           &session);
  ok = ok && append_options(&iterator, {});
  DBusError dbus_error;
  dbus_error_init(&dbus_error);
  DBusMessage* reply = nullptr;
  if (ok) {
    reply = dbus_connection_send_with_reply_and_block(bus_, message, 30000,
                                                      &dbus_error);
    if (reply == nullptr) {
      err = std::string("OpenPipeWireRemote failed: ") +
            (dbus_error_is_set(&dbus_error) && dbus_error.message != nullptr
                 ? dbus_error.message
                 : "no reply");
      ok = false;
    }
  } else {
    err = "OpenPipeWireRemote: cannot build the method call";
  }
  dbus_message_unref(message);
  dbus_error_free(&dbus_error);
  if (!ok) return -1;
  int received = -1;
  if (!dbus_message_get_args(reply, nullptr, DBUS_TYPE_UNIX_FD, &received,
                             DBUS_TYPE_INVALID)) {
    received = -1;
  }
  // The descriptor belongs to the reply: duplicate it before unref, and leave
  // the original for libdbus to close.
  if (received >= 0) pipewire_fd_ = ::dup(received);
  dbus_message_unref(reply);
  if (pipewire_fd_ < 0) {
    err = "OpenPipeWireRemote returned no file descriptor";
    return -1;
  }
  return ::dup(pipewire_fd_);
}

bool portal::pointer_absolute(const portal_stream& stream, double x, double y) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) return false;
  const double width = static_cast<double>(stream_logical_width(stream));
  const double height = static_cast<double>(stream_logical_height(stream));
  if (width <= 0.0 || height <= 0.0) return false;
  x = x < 0.0 ? 0.0 : (x > width - 1.0 ? width - 1.0 : x);
  y = y < 0.0 ? 0.0 : (y > height - 1.0 ? height - 1.0 : y);
  return send_notify(
      bus_, "NotifyPointerMotionAbsolute", session_path_,
      [stream, x, y](DBusMessageIter* iterator) {
        const dbus_uint32_t node = stream.node_id;
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_UINT32, &node);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_DOUBLE, &x);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_DOUBLE, &y);
      });
}

bool portal::pointer_button(int evdev_button, bool down) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) return false;
  return send_notify(
      bus_, "NotifyPointerButton", session_path_,
      [evdev_button, down](DBusMessageIter* iterator) {
        const dbus_int32_t button = evdev_button;
        const dbus_uint32_t state = down ? 1u : 0u;
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_INT32, &button);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_UINT32, &state);
      });
}

bool portal::pointer_axis(int axis, int steps) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) return false;
  return send_notify(
      bus_, "NotifyPointerAxisDiscrete", session_path_,
      [axis, steps](DBusMessageIter* iterator) {
        const dbus_uint32_t axis_value = static_cast<uint32_t>(axis);
        const dbus_int32_t steps_value = steps;
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_UINT32, &axis_value);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_INT32, &steps_value);
      });
}

bool portal::keyboard_keycode(uint32_t evdev_keycode, bool down) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) return false;
  return send_notify(
      bus_, "NotifyKeyboardKeycode", session_path_,
      [evdev_keycode, down](DBusMessageIter* iterator) {
        const dbus_int32_t keycode = static_cast<dbus_int32_t>(evdev_keycode);
        const dbus_uint32_t state = down ? 1u : 0u;
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_INT32, &keycode);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_UINT32, &state);
      });
}

bool portal::keyboard_keysym(uint32_t keysym, bool down) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!started_ || bus_ == nullptr) return false;
  return send_notify(
      bus_, "NotifyKeyboardKeysym", session_path_,
      [keysym, down](DBusMessageIter* iterator) {
        const dbus_int32_t value = static_cast<dbus_int32_t>(keysym);
        const dbus_uint32_t state = down ? 1u : 0u;
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_INT32, &value);
        dbus_message_iter_append_basic(iterator, DBUS_TYPE_UINT32, &state);
      });
}

}  // namespace molink::wayland

#endif  // MOLINK_HAVE_WAYLAND
