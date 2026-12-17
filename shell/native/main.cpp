// moLink desktop shell — GTK 3 + WebKitGTK 4.1.
//
// Starts molink-core, reads its ready line, then loads the UI that the core
// serves at "/" into a system WebView. No Rust, no bundled browser engine.

#include <gtk/gtk.h>
#include <gio/gio.h>
#include <gdk/gdkkeysyms.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#ifdef MOLINK_HAVE_XI2
#include <X11/extensions/XInput2.h>
#endif
#endif
#include <glib-unix.h>
#include <webkit2/webkit2.h>
#include <cairo.h>
#include <jsc/jsc.h>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdarg>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "../common/tray_settings.h"

namespace tray = molink::tray;

// Defined after the anonymous namespace with the other tray helpers. The
// window-state handler below defers to it when the WM iconifies the window.
void hide_to_tray(GtkWidget* window);

namespace {

namespace fs = std::filesystem;

pid_t g_core_pid = -1;
bool g_smoke = false;
bool g_smoke_done = false;
int g_exit_code = 0;
std::string g_core_host;
bool g_core_tls = false;

// Tray / autostart. `--tray` is the login launch: create everything, stay in
// the tray and do not map the main window. `g_quitting` makes the window's
// delete-event a real exit instead of another hide.
bool g_start_hidden = false;
bool g_quitting = false;
bool g_autostart = false;
bool g_close_to_tray = false;
int g_active_port = 0;
tray::prefs g_shell_prefs;

// Single-instance guard: the first shell listens on a per-user Unix socket;
// later launches send "show" and exit. Pop-outs (--url) and smoke tests are
// deliberately exempt.
int g_instance_fd = -1;
std::string g_instance_path;
GtkWidget* g_main_window = nullptr;
WebKitWebView* g_web_view = nullptr;

// --- drag-out --------------------------------------------------------------
//
// The page cannot start an OS-level drag from remote bytes. It downloads the
// selection into a per-gesture cache folder and posts `drag-out:<json>`; this
// side starts a real text/uri-list drag at the pointer. If the user cancels,
// the cache stays for five minutes (the retry may still be dragging); after a
// successful drop it is removed one minute later, when the target has read it.
struct DragOutState {
  std::string dir;
  std::vector<std::string> uris;
  std::string plain;
  std::string copied;
  guint cleanup_source = 0;
};

DragOutState* g_drag_out = nullptr;

// --- X11 keyboard grab -----------------------------------------------------
//
// The desktop environment's window manager owns Super/Alt combos, so the page
// never sees them. While the remote picture is focused the page may ask us to
// take an active X11 keyboard grab: every key then reaches our window (and
// WebKit) instead of the WM, and the existing event.code forwarding sends
// Win+R and friends to the remote unchanged. Wayland has no equivalent hook
// for an application, so this path is X11-only.
//
// The grab is a privileged state: a missed release locks the user out of their
// own keyboard. Every exit path below is deliberate.
constexpr gint64 kGrabDebounceUsec = 300 * 1000;
/// How often the watchdog re-checks the two conditions that own the grab.
/// The pointer itself is not grabbed, so this poll is what notices it leaving
/// the remote picture; 100 ms is short enough to feel immediate.
constexpr guint kGrabWatchdogIntervalMs = 100;
/// Slack around the picture so the last pixel, or one pixel past it after
/// rounding, still counts as inside.
constexpr double kGrabEdgeTolerancePx = 4.0;

bool g_keyboard_grabbed = false;
/// XI2 device id of the active keyboard grab, -1 when no grab is held.
int g_xi_device_id = -1;
/// The page still wants the grab, even if the pointer or a focus blip made us
/// drop it. The watchdog re-arms the grab as soon as both conditions hold.
bool g_grab_requested = false;
/// Swallow the Escape key release after the local escape combo fired.
bool g_swallow_escape_release = false;
gint64 g_grab_started_us = 0;
guint g_grab_release_source = 0;
guint g_grab_watchdog_source = 0;
bool g_grab_debounce_noted = false;
/// Last "not yet" reason, so a 10 Hz watchdog does not repeat it every tick.
std::string g_grab_defer_reason;
/// Whether a page has already finished loading in this window. A later load is
/// a reload/navigation whose previous page may have left a grab behind.
bool g_page_loaded_once = false;

/// The remote picture rectangle, normalised to the window (0..1). The page
/// owns the layout (toolbar, letterboxing, scrolling), so it publishes this
/// over the bridge; the shell only combines it with the live pointer. Until a
/// page publishes one, the whole window counts as the picture.
struct GrabSurfaceRect {
  double x = 0.0;
  double y = 0.0;
  double width = 1.0;
  double height = 1.0;
};

GrabSurfaceRect g_grab_surface;

void shell_log_grab(const char* format, ...) {
  std::FILE* log = std::fopen("/tmp/molink-shell.log", "a");
  if (log == nullptr) return;
  std::fprintf(log, "[grab %.3f] ", g_get_real_time() / 1000000.0);
  va_list args;
  va_start(args, format);
  std::vfprintf(log, format, args);
  va_end(args);
  std::fputc('\n', log);
  std::fclose(log);
}

/// Startup/core-discovery trace: the terminal is not always visible when the
/// app is launched from a desktop menu, so mirror the lines into the same
/// /tmp/molink-shell.log the rest of the shell writes.
void shell_log(const char* format, ...) {
  va_list args;
  va_start(args, format);
  std::vfprintf(stderr, format, args);
  va_end(args);
  std::fputc('\n', stderr);
  std::FILE* log = std::fopen("/tmp/molink-shell.log", "a");
  if (log == nullptr) return;
  std::fprintf(log, "[shell %.3f] ", g_get_real_time() / 1000000.0);
  va_start(args, format);
  std::vfprintf(log, format, args);
  va_end(args);
  std::fputc('\n', log);
  std::fclose(log);
}

void shell_eval_js(const char* script) {
  if (g_web_view == nullptr) return;
  webkit_web_view_evaluate_javascript(g_web_view, script, -1, nullptr, nullptr,
                                      nullptr, nullptr, nullptr);
}

bool session_is_wayland() {
  const char* type = g_getenv("XDG_SESSION_TYPE");
  if (type != nullptr && g_ascii_strcasecmp(type, "wayland") == 0) return true;
  const char* display = g_getenv("WAYLAND_DISPLAY");
  return display != nullptr && display[0] != '\0';
}

/// X11 is the only backend where an application grab can intercept the
/// desktop's own shortcuts. A Wayland session is refused even if GTK happens
/// to run through XWayland, because the compositor keeps Super/Alt+Tab.
bool keyboard_grab_supported(GtkWidget* window) {
#if defined(GDK_WINDOWING_X11) && defined(MOLINK_HAVE_XI2)
  if (session_is_wayland()) return false;
  GdkDisplay* display = window != nullptr ? gtk_widget_get_display(window)
                                           : gdk_display_get_default();
  return display != nullptr && GDK_IS_X11_DISPLAY(display);
#else
  (void)window;
  return false;
#endif
}

void report_grab_status(const char* status) {
  gchar* script = g_strdup_printf(
      "window.dispatchEvent(new CustomEvent('molink-grab',{detail:'%s'}))",
      status);
  shell_eval_js(script);
  g_free(script);
}

/// Tells the page (which may already have mounted) whether this shell can grab
/// at all, and leaves the answer readable synchronously.
void publish_grab_support() {
  const bool supported = keyboard_grab_supported(g_main_window);
  const char* status = supported ? "off" : "unsupported";
  gchar* script = g_strdup_printf(
      "window.__molinkGrabSupported=%s;"
      "window.dispatchEvent(new CustomEvent('molink-grab',{detail:'%s'}));",
      supported ? "true" : "false", status);
  shell_eval_js(script);
  g_free(script);
  shell_log_grab("support=%s", supported ? "x11" : "unsupported");
}

bool x_focus_is_ours(GtkWidget* window);

void stop_grab_watchdog() {
  if (g_grab_watchdog_source != 0) {
    g_source_remove(g_grab_watchdog_source);
    g_grab_watchdog_source = 0;
  }
}

/// Records why a requested grab is not active yet. The watchdog runs often, so
/// only a change of reason returns true (and is worth logging/reporting).
bool note_grab_defer(const char* reason) {
  if (g_grab_defer_reason == reason) return false;
  g_grab_defer_reason = reason;
  shell_log_grab("grab deferred: %s", reason);
  return true;
}

bool grab_window_iconified(GtkWidget* window) {
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  return gdk_window != nullptr &&
         (gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_ICONIFIED) != 0;
}

/// Pointer position and window size in the same (device-pixel) coordinate
/// system. Normalising by the window size keeps the page's CSS rectangle and
/// this geometry comparable regardless of the display scale factor.
bool query_pointer(GtkWidget* window, int& x, int& y, int& width, int& height) {
#if defined(GDK_WINDOWING_X11) && defined(MOLINK_HAVE_XI2)
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window == nullptr) return false;
  Display* display = GDK_DISPLAY_XDISPLAY(gtk_widget_get_display(window));
  const Window xid = gdk_x11_window_get_xid(gdk_window);
  Window root_return = None;
  Window child_return = None;
  int root_x = 0;
  int root_y = 0;
  unsigned int mask = 0;
  if (XQueryPointer(display, xid, &root_return, &child_return, &root_x,
                    &root_y, &x, &y, &mask) == False) {
    return false;
  }
  width = gdk_window_get_width(gdk_window);
  height = gdk_window_get_height(gdk_window);
  return width > 0 && height > 0;
#else
  (void)window;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
  return false;
#endif
}

/// Whether the pointer is inside the remote picture (plus a few pixels of
/// slack). The picture is the page's rectangle; a pointer that left the window
/// yields coordinates outside it.
bool pointer_in_remote_picture(GtkWidget* window) {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
  if (!query_pointer(window, x, y, width, height)) return false;
  const double nx = static_cast<double>(x) / static_cast<double>(width);
  const double ny = static_cast<double>(y) / static_cast<double>(height);
  if (g_grab_surface.width <= 0.0 || g_grab_surface.height <= 0.0) return false;
  const double tolerance_x = kGrabEdgeTolerancePx / width;
  const double tolerance_y = kGrabEdgeTolerancePx / height;
  const double left = g_grab_surface.x;
  const double top = g_grab_surface.y;
  const double right = g_grab_surface.x + g_grab_surface.width;
  const double bottom = g_grab_surface.y + g_grab_surface.height;
  return nx >= left - tolerance_x && nx <= right + tolerance_x &&
         ny >= top - tolerance_y && ny <= bottom + tolerance_y;
}

/// The page publishes the remote picture as four ratios of the viewport
/// (`grab-surface:x,y,width,height`), so CSS pixels and X11 device pixels never
/// have to agree. Ratios keep working across display scaling and window sizes.
bool parse_surface_ratios(const std::string& payload, double (&values)[4]) {
  const char* cursor = payload.c_str();
  for (int index = 0; index < 4; ++index) {
    char* end = nullptr;
    const double value = std::strtod(cursor, &end);
    if (end == cursor || !std::isfinite(value)) return false;
    values[index] = value;
    cursor = end;
    if (index < 3) {
      if (*cursor != ',') return false;
      ++cursor;
    }
  }
  return *cursor == '\0';
}

void apply_grab_surface(const std::string& payload) {
  if (payload == "none") {
    // The page hid its picture: nothing counts as inside until a new rect
    // arrives, so a held grab is dropped on the next watchdog tick.
    g_grab_surface = GrabSurfaceRect{};
    g_grab_surface.width = 0.0;
    g_grab_surface.height = 0.0;
    return;
  }
  double values[4] = {0.0, 0.0, 1.0, 1.0};
  if (!parse_surface_ratios(payload, values)) {
    shell_log_grab("ignoring malformed grab surface: %s", payload.c_str());
    return;
  }
  g_grab_surface.x = std::clamp(values[0], -8.0, 8.0);
  g_grab_surface.y = std::clamp(values[1], -8.0, 8.0);
  g_grab_surface.width = std::clamp(values[2], 0.0, 8.0);
  g_grab_surface.height = std::clamp(values[3], 0.0, 8.0);
}

void release_keyboard_grab(const char* reason) {
  if (g_grab_release_source != 0) {
    g_source_remove(g_grab_release_source);
    g_grab_release_source = 0;
  }
  if (!g_keyboard_grabbed) {
    // The page may still want the grab; leave the watchdog running so the next
    // tick can re-arm it when the pointer/focus conditions hold again.
    if (!g_grab_requested) stop_grab_watchdog();
    return;
  }
#if defined(GDK_WINDOWING_X11) && defined(MOLINK_HAVE_XI2)
  GdkDisplay* display = g_main_window != nullptr
                            ? gtk_widget_get_display(g_main_window)
                            : gdk_display_get_default();
  if (display != nullptr && GDK_IS_X11_DISPLAY(display) &&
      g_xi_device_id >= 0) {
    XIUngrabDevice(GDK_DISPLAY_XDISPLAY(display), g_xi_device_id,
                   CurrentTime);
  }
  g_xi_device_id = -1;
#endif
  const gint64 held_ms =
      (g_get_monotonic_time() - g_grab_started_us) / 1000;
  g_keyboard_grabbed = false;
  g_grab_started_us = 0;
  const char* state_reason =
      std::strcmp(reason, "pointer_out") == 0 ? "pointer_out" : "focus_lost";
  shell_log_grab("input.grab active=0 reason=%s detail=%s after "
                 "%" G_GINT64_FORMAT " ms",
                 state_reason, reason, held_ms);
  if (!g_grab_requested) stop_grab_watchdog();
  // The grab may have swallowed part of a local shortcut (notably the escape
  // combo). Let the page release every key it already forwarded, so the
  // remote never keeps Ctrl/Alt/Shift held.
  shell_eval_js(
      "if(window.__molinkReleaseKeys)window.__molinkReleaseKeys()");
  // Never touch the local clipboard/selection here. If this machine still owns
  // the clipboard (remote text or staged files), releasing the keyboard grab
  // must not clear it: the selection keeps being served to local apps.
  report_grab_status("off");
}

gboolean grab_watchdog(gpointer data);
void attempt_keyboard_grab(GtkWidget* window);

void ensure_grab_watchdog(GtkWidget* window) {
  if (g_grab_watchdog_source != 0) return;
  // One poller owns both directions: it releases as soon as a condition stops
  // holding and re-arms the grab when they hold again. No other path creates
  // a keyboard grab.
  g_grab_watchdog_source =
      g_timeout_add(kGrabWatchdogIntervalMs, grab_watchdog, window);
}

/// The page asked for the grab (its keyboard-mapping setting is on and the
/// remote picture has focus). Remember the wish, then let the watchdog decide
/// whether the pointer and window conditions allow it right now.
void grab_keyboard(GtkWidget* window) {
  if (window == nullptr) return;
  if (g_keyboard_grabbed) {
    shell_log_grab("grab ignored: already grabbed");
    report_grab_status("on");
    return;
  }
  g_grab_requested = true;
  g_grab_defer_reason.clear();
  ensure_grab_watchdog(window);
  attempt_keyboard_grab(window);
}

/// Takes the XI2 grab only while the window is active and the pointer is over
/// the remote picture. Called on the page's request and on every watchdog tick;
/// a failure leaves the request pending so the next tick can retry.
void attempt_keyboard_grab(GtkWidget* window) {
  if (window == nullptr || !g_grab_requested || g_keyboard_grabbed) return;
  if (!keyboard_grab_supported(window)) {
    shell_log_grab("grab refused: %s",
                   session_is_wayland() ? "wayland" : "not x11");
    g_grab_requested = false;
    stop_grab_watchdog();
    report_grab_status("unsupported");
    return;
  }
#if defined(GDK_WINDOWING_X11) && defined(MOLINK_HAVE_XI2)
  if (!gtk_widget_get_realized(window)) gtk_widget_realize(window);
  // Either condition failing is not an error: the watchdog retries. Log only
  // when the reason changes, so a 10 Hz poll stays quiet.
  if (!gtk_window_is_active(GTK_WINDOW(window))) {
    if (note_grab_defer("window is not active")) report_grab_status("off");
    return;
  }
  if (!x_focus_is_ours(window)) {
    if (note_grab_defer("x focus is elsewhere")) report_grab_status("off");
    return;
  }
  if (grab_window_iconified(window)) {
    if (note_grab_defer("window is iconified")) report_grab_status("off");
    return;
  }
  if (!pointer_in_remote_picture(window)) {
    if (note_grab_defer("pointer is outside the picture")) {
      report_grab_status("off");
    }
    return;
  }
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window == nullptr) {
    if (note_grab_defer("window has no GdkWindow")) {
      report_grab_status("failed");
    }
    return;
  }
  GdkDisplay* display = gtk_widget_get_display(window);
  Display* xdisplay = GDK_DISPLAY_XDISPLAY(display);
  const Window xid = gdk_x11_window_get_xid(gdk_window);
  // XGrabKeyboard is a core-protocol grab. GTK3 consumes key events through
  // XInput2, and a core grab's events (delivered to the grab window rather
  // than the focus window) never reach gtk_widget key-press-event: the X
  // events arrive, but GDK drops them, so WebKit sees nothing and even the
  // local escape combo cannot fire. An XI2 grab on the master keyboard is
  // translated by GDK normally and still overrides the WM's Super/Alt grabs.
  int device = -1;
  int device_count = 0;
  XIDeviceInfo* devices =
      XIQueryDevice(xdisplay, XIAllMasterDevices, &device_count);
  if (devices != nullptr) {
    for (int i = 0; i < device_count; ++i) {
      if (devices[i].use == XIMasterKeyboard) {
        device = devices[i].deviceid;
        break;
      }
    }
    XIFreeDeviceInfo(devices);
  }
  if (device < 0) {
    if (note_grab_defer("no master keyboard")) {
      report_grab_status("failed");
    }
    return;
  }
  unsigned char key_mask_bits[XIMaskLen(XI_LASTEVENT)] = {0};
  XISetMask(key_mask_bits, XI_KeyPress);
  XISetMask(key_mask_bits, XI_KeyRelease);
  XIEventMask event_mask;
  event_mask.deviceid = XIAllMasterDevices;
  event_mask.mask_len = XIMaskLen(XI_LASTEVENT);
  event_mask.mask = key_mask_bits;
  const int status =
      XIGrabDevice(xdisplay, device, xid, CurrentTime, None, GrabModeAsync,
                   GrabModeAsync, False, &event_mask);
  if (status != GrabSuccess) {
    const char* name = "unknown";
    switch (status) {
      case AlreadyGrabbed: name = "AlreadyGrabbed"; break;
      case GrabInvalidTime: name = "GrabInvalidTime"; break;
      case GrabNotViewable: name = "GrabNotViewable"; break;
      case GrabFrozen: name = "GrabFrozen"; break;
      default: break;
    }
    const std::string detail = std::string("grab failed: ") + name;
    if (g_grab_defer_reason != detail) {
      g_grab_defer_reason = detail;
      shell_log_grab("%s (%d)", detail.c_str(), status);
      report_grab_status("failed");
    }
    return;
  }
  g_xi_device_id = device;
  g_keyboard_grabbed = true;
  g_grab_defer_reason.clear();
  g_grab_debounce_noted = false;
  g_grab_started_us = g_get_monotonic_time();
  shell_log_grab("input.grab active=1 reason=pointer_in xid=0x%lx device=%d",
                 static_cast<unsigned long>(xid), device);
  report_grab_status("on");
#else
  (void)window;
#endif
}

/// True while the X input focus still belongs to this toplevel (GTK's focus
/// proxy is a child, so walk up). An active XI2 grab can hide FocusOut from
/// GTK, which makes a polled check the only reliable release trigger.
bool x_focus_is_ours(GtkWidget* window) {
#if defined(GDK_WINDOWING_X11) && defined(MOLINK_HAVE_XI2)
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window == nullptr) return false;
  Display* display = GDK_DISPLAY_XDISPLAY(gtk_widget_get_display(window));
  const Window ours = gdk_x11_window_get_xid(gdk_window);
  Window focus = None;
  int revert = RevertToNone;
  XGetInputFocus(display, &focus, &revert);
  while (focus != None && focus != PointerRoot) {
    if (focus == ours) return true;
    if (focus == DefaultRootWindow(display)) return false;
    Window root = None;
    Window parent = None;
    Window* children = nullptr;
    unsigned int count = 0;
    if (!XQueryTree(display, focus, &root, &parent, &children, &count)) {
      return false;
    }
    if (children != nullptr) XFree(children);
    if (parent == focus || parent == None) return false;
    focus = parent;
  }
  return false;
#else
  (void)window;
  return false;
#endif
}

gboolean grab_watchdog(gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  if (window == nullptr || (!g_grab_requested && !g_keyboard_grabbed)) {
    g_grab_watchdog_source = 0;
    return G_SOURCE_REMOVE;
  }
  if (!g_keyboard_grabbed) {
    // The pointer came back, or the window regained focus: re-arm. The
    // attempt checks both conditions itself.
    attempt_keyboard_grab(window);
    return G_SOURCE_CONTINUE;
  }
  // A minimized window must never keep the keyboard captured.
  if (grab_window_iconified(window)) {
    release_keyboard_grab("iconified");
    return G_SOURCE_CONTINUE;
  }
  // The pointer leaving the remote picture is immediate: unlike X focus, the
  // geometry does not flicker, so there is no debounce here. Releasing hands
  // the keyboard back to the desktop and to local shortcuts.
  if (!pointer_in_remote_picture(window)) {
    release_keyboard_grab("pointer_out");
    return G_SOURCE_CONTINUE;
  }
  // Same debounce as the focus handler: X11 can flicker focus for a moment
  // right after a grab, and releasing there would undo the grab instantly.
  if (!gtk_window_is_active(GTK_WINDOW(window)) || !x_focus_is_ours(window)) {
    if (g_get_monotonic_time() - g_grab_started_us < kGrabDebounceUsec) {
      if (!g_grab_debounce_noted) {
        g_grab_debounce_noted = true;
        shell_log_grab("focus left during 300 ms debounce; holding grab");
      }
      return G_SOURCE_CONTINUE;
    }
    release_keyboard_grab("focus_lost");
    return G_SOURCE_CONTINUE;
  }
  return G_SOURCE_CONTINUE;
}

gboolean grab_release_check(gpointer data) {
  g_grab_release_source = 0;
  if (!g_keyboard_grabbed) return G_SOURCE_REMOVE;
  GtkWidget* window = GTK_WIDGET(data);
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  const bool iconified =
      gdk_window != nullptr &&
      (gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_ICONIFIED) != 0;
  if (!gtk_window_is_active(GTK_WINDOW(window)) || !x_focus_is_ours(window) ||
      iconified) {
    release_keyboard_grab(iconified ? "iconified (debounced)"
                                    : "focus-out (debounced)");
  } else {
    // The grab itself makes X11 focus flicker right after it starts; the
    // window is still active, so keep it.
    shell_log_grab("focus jitter settled; keeping grab");
  }
  return G_SOURCE_REMOVE;
}

gboolean on_grab_focus_out(GtkWidget* window, GdkEventFocus*, gpointer) {
  if (!g_keyboard_grabbed) return FALSE;
  const gint64 elapsed_us = g_get_monotonic_time() - g_grab_started_us;
  if (elapsed_us < kGrabDebounceUsec) {
    // RustDesk sees ~10 Hz focus-out/focus-in pairs on X11 right after a
    // grab. Do not release on the first one: re-check once the debounce
    // window has passed, and release only if the window is still unfocused.
    const gint64 remaining_ms = (kGrabDebounceUsec - elapsed_us + 999) / 1000;
    if (g_grab_release_source == 0) {
      shell_log_grab("focus-out %" G_GINT64_FORMAT
                     " ms after grab; re-check in %" G_GINT64_FORMAT " ms",
                     elapsed_us / 1000, remaining_ms);
      g_grab_release_source = g_timeout_add(
          static_cast<guint>(remaining_ms), grab_release_check, window);
    } else {
      shell_log_grab("focus-out within debounce; already scheduled");
    }
    return FALSE;
  }
  release_keyboard_grab("focus-out");
  return FALSE;
}

gboolean grab_again_idle(gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  if (g_grab_requested && !g_keyboard_grabbed &&
      gtk_window_is_active(GTK_WINDOW(window))) {
    shell_log_grab("window active again; restoring requested grab");
    grab_keyboard(window);
  }
  return G_SOURCE_REMOVE;
}

gboolean on_grab_focus_in(GtkWidget* window, GdkEventFocus*, gpointer) {
  if (g_grab_release_source != 0) {
    g_source_remove(g_grab_release_source);
    g_grab_release_source = 0;
    shell_log_grab("focus returned within debounce; release cancelled");
  }
  // An auto-release (focus-out/unmap/iconify) keeps the page's request alive;
  // once the window is active again the remote picture is still focused, so
  // restore the grab. Deferred out of this signal to avoid re-entrancy.
  if (!g_keyboard_grabbed && g_grab_requested) {
    g_idle_add(grab_again_idle, window);
  }
  return FALSE;
}

void on_grab_unmap(GtkWidget*, gpointer) {
  release_keyboard_grab("unmap");
}

/// Runs before GTK delivers the key to the focused WebView, so the local
/// escape combo cannot be swallowed by the page or the remote.
gint on_grab_key_snooper(GtkWidget*, GdkEventKey* event, gpointer) {
  if (event == nullptr) return FALSE;
  if (event->type == GDK_KEY_RELEASE && g_swallow_escape_release &&
      event->keyval == GDK_KEY_Escape) {
    g_swallow_escape_release = false;
    return TRUE;
  }
  if (event->type != GDK_KEY_PRESS || !g_keyboard_grabbed) return FALSE;
  const guint required = GDK_CONTROL_MASK | GDK_MOD1_MASK | GDK_SHIFT_MASK;
  if ((event->state & required) != required) return FALSE;
  if (event->keyval != GDK_KEY_Escape) return FALSE;
  shell_log_grab("escape combo pressed; releasing local grab");
  g_swallow_escape_release = true;
  g_grab_requested = false;
  g_grab_defer_reason.clear();
  release_keyboard_grab("escape combo");
  // The page shows the matching local toast: the keyboard went back to the
  // desktop, so the user is not left wondering where their keys are going.
  shell_eval_js(
      "window.dispatchEvent(new CustomEvent('molink-grab-released',"
      "{detail:'escape'}))");
  return TRUE;  // The page must not forward half of a shortcut.
}

std::string exe_dir() {
  std::error_code ec;
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
  if (ec) return std::string();
  return exe.parent_path().string();
}

std::string first_existing(const std::vector<fs::path>& candidates) {
  std::error_code ec;
  for (const fs::path& candidate : candidates) {
    if (fs::is_regular_file(candidate, ec)) return candidate.lexically_normal().string();
  }
  return std::string();
}

std::string find_core() {
  if (const char* env = std::getenv("MOLINK_CORE")) {
    if (fs::is_regular_file(env)) return env;
  }
  const std::string dir = exe_dir();
  std::vector<fs::path> candidates;
  if (!dir.empty()) {
    candidates.push_back(fs::path(dir) / "molink-core");
    candidates.push_back(fs::path(dir) / "../lib/molink/molink-core");
    candidates.push_back(fs::path(dir) / "../../../backend/build/molink-core");
    candidates.push_back(fs::path(dir) / "../../../backend/build/Release/molink-core");
  }
  candidates.push_back("backend/build/molink-core");
  candidates.push_back("../backend/build/molink-core");
  candidates.push_back("../../backend/build/molink-core");
  return first_existing(candidates);
}

std::string find_web_root() {
  if (const char* env = std::getenv("MOLINK_WEB_ROOT")) {
    if (fs::is_regular_file(fs::path(env) / "index.html")) return env;
  }
  const std::string dir = exe_dir();
  std::vector<fs::path> candidates;
  if (!dir.empty()) {
    candidates.push_back(fs::path(dir) / "web");
    candidates.push_back(fs::path(dir) / "../web");
    candidates.push_back(fs::path(dir) / "../share/molink/web");
    candidates.push_back(fs::path(dir) / "../../../frontend/dist");
  }
  candidates.push_back("frontend/dist");
  candidates.push_back("../frontend/dist");
  candidates.push_back("../../frontend/dist");
  for (const fs::path& candidate : candidates) {
    std::error_code ec;
    if (fs::is_regular_file(candidate / "index.html", ec)) {
      return candidate.lexically_normal().string();
    }
  }
  return std::string();
}

bool json_number(const std::string& json, const char* key, long& out) {
  const std::string needle = std::string("\"") + key + "\":";
  std::size_t pos = json.find(needle);
  if (pos == std::string::npos) return false;
  pos += needle.size();
  while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
  long value = 0;
  std::size_t digits = 0;
  while (pos < json.size() && json[pos] >= '0' && json[pos] <= '9') {
    value = value * 10 + (json[pos] - '0');
    ++pos;
    ++digits;
  }
  if (digits == 0) return false;
  out = value;
  return true;
}

bool json_string(const std::string& json, const char* key, std::string& out) {
  const std::string needle = std::string("\"") + key + "\":\"";
  std::size_t pos = json.find(needle);
  if (pos == std::string::npos) return false;
  pos += needle.size();
  const std::size_t end = json.find('"', pos);
  if (end == std::string::npos) return false;
  out = json.substr(pos, end - pos);
  return true;
}

/// A core that is already listening and answered /api/device. The desktop
/// shell reuses it instead of starting a second one: the moLinkSession
/// service/helper keeps a core resident so the host stays reachable, and a
/// second process cannot bind the same port.
struct running_core {
  int port = 0;
  long pid = 0;
  std::string token;
  std::string client_token;
  bool tls = false;
};

std::string shell_config_directory() {
  const char* override_dir = std::getenv("MOLINK_CONFIG_DIR");
  if (override_dir != nullptr && *override_dir != '\0') return override_dir;
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  if (xdg != nullptr && *xdg != '\0') return std::string(xdg) + "/molink";
  const char* home = std::getenv("HOME");
  return home != nullptr && *home != '\0'
             ? std::string(home) + "/.config/molink"
             : std::string();
}

/// The port the core persists (`--port` overrides it). Probing only 28418
/// would miss a user who changed the setting in the UI.
int persisted_core_port() {
  const std::string dir = shell_config_directory();
  if (dir.empty()) return 0;
  std::FILE* file = std::fopen((dir + "/tcp_port").c_str(), "r");
  if (file == nullptr) return 0;
  char value[32] = {};
  const size_t got = std::fread(value, 1, sizeof(value) - 1, file);
  std::fclose(file);
  if (got == 0) return 0;
  const int port = std::atoi(value);
  return port > 0 && port <= 65535 ? port : 0;
}

std::vector<int> core_probe_ports() {
  std::vector<int> ports;
  auto add = [&ports](int port) {
    if (port <= 0 || port > 65535) return;
    for (int existing : ports) {
      if (existing == port) return;
    }
    ports.push_back(port);
  };
  const char* env_port = std::getenv("MOLINK_CORE_PORT");
  if (env_port != nullptr) add(std::atoi(env_port));
  add(persisted_core_port());
  add(28418);
  return ports;
}

bool decode_chunked_body(const std::string& encoded, std::string& out) {
  std::size_t pos = 0;
  while (pos < encoded.size()) {
    const std::size_t line_end = encoded.find("\r\n", pos);
    if (line_end == std::string::npos) return false;
    std::string size_text = encoded.substr(pos, line_end - pos);
    const std::size_t semi = size_text.find(';');
    if (semi != std::string::npos) size_text.resize(semi);
    const unsigned long size = std::strtoul(size_text.c_str(), nullptr, 16);
    if (size == 0) return true;
    pos = line_end + 2;
    if (size > encoded.size() - pos) return false;
    out.append(encoded, pos, size);
    pos += size;
    if (encoded.compare(pos, 2, "\r\n") != 0) return false;
    pos += 2;
  }
  return true;
}

/// Minimal loopback HTTP/1.1 GET (Connection: close). The native shell links
/// no HTTP client, and the probe must not depend on curl being installed.
/// The whole exchange is bounded at 500 ms, matching the startup budget.
bool core_http_get(int port, const std::string& path, std::string& body) {
  body.clear();
  const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds(500);
  auto remaining_ms = [&deadline]() {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                          deadline - std::chrono::steady_clock::now())
                          .count();
    return left > 0 ? static_cast<int>(left) : 0;
  };

  bool connected = false;
  const int rc =
      ::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address));
  if (rc == 0) {
    connected = true;
  } else if (errno == EINPROGRESS) {
    pollfd descriptor{fd, POLLOUT, 0};
    if (::poll(&descriptor, 1, remaining_ms()) > 0) {
      int error = 0;
      socklen_t length = sizeof(error);
      connected = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) == 0 &&
                  error == 0;
    }
  }
  if (!connected) {
    ::close(fd);
    return false;
  }

  const std::string request =
      "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1:" +
      std::to_string(port) +
      "\r\nAccept: application/json\r\nConnection: close\r\n\r\n";
  std::size_t sent = 0;
  while (sent < request.size()) {
    const ssize_t wrote =
        ::send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
    if (wrote > 0) {
      sent += static_cast<std::size_t>(wrote);
      continue;
    }
    if (wrote < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd descriptor{fd, POLLOUT, 0};
      if (::poll(&descriptor, 1, remaining_ms()) <= 0) break;
      continue;
    }
    break;
  }
  std::string response;
  while (remaining_ms() > 0) {
    pollfd descriptor{fd, POLLIN, 0};
    if (::poll(&descriptor, 1, remaining_ms()) <= 0) break;
    char buffer[4096];
    const ssize_t got = ::read(fd, buffer, sizeof(buffer));
    if (got <= 0) break;
    response.append(buffer, static_cast<std::size_t>(got));
    if (response.size() > 512 * 1024) break;
  }
  ::close(fd);
  if (sent != request.size()) return false;

  const std::size_t header_end = response.find("\r\n\r\n");
  if (header_end == std::string::npos) return false;
  const std::string headers = response.substr(0, header_end);
  if (headers.compare(0, 7, "HTTP/1.") != 0) return false;
  const std::size_t space = headers.find(' ');
  if (space == std::string::npos) return false;
  if (std::atoi(headers.c_str() + space + 1) != 200) return false;
  std::string lower = headers;
  for (char& ch : lower) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  std::string payload = response.substr(header_end + 4);
  if (lower.find("transfer-encoding: chunked") != std::string::npos) {
    if (!decode_chunked_body(payload, body)) return false;
  } else {
    const std::size_t length_pos = lower.find("content-length:");
    if (length_pos != std::string::npos) {
      const long length =
          std::atol(lower.c_str() + length_pos + std::string("content-length:").size());
      if (length >= 0 && static_cast<std::size_t>(length) < payload.size()) {
        payload.resize(static_cast<std::size_t>(length));
      }
    }
    body = std::move(payload);
  }
  return !body.empty();
}

bool probe_core(int port, running_core& out) {
  std::string body;
  if (!core_http_get(port, "/api/device", body)) return false;
  long parsed_port = 0;
  std::string token;
  std::string client_token;
  if (!json_number(body, "port", parsed_port) || parsed_port <= 0 ||
      !json_string(body, "token", token) ||
      !json_string(body, "client_token", client_token) ||
      client_token.empty()) {
    return false;
  }
  out.port = static_cast<int>(parsed_port);
  out.token = token;
  out.client_token = client_token;
  out.tls = body.find("\"tls\":true") != std::string::npos;
  out.pid = 0;
  json_number(body, "pid", out.pid);
  return true;
}

bool find_running_core(running_core& out) {
  for (int port : core_probe_ports()) {
    running_core candidate;
    if (probe_core(port, candidate)) {
      out = candidate;
      return true;
    }
  }
  return false;
}

/// The last @p count non-empty lines of the core's stdout, for the error box.
std::string tail_lines(const std::string& text, int count) {
  std::vector<std::string> lines;
  std::size_t start = 0;
  while (start < text.size()) {
    const std::size_t end = text.find('\n', start);
    std::string line = text.substr(
        start, end == std::string::npos ? std::string::npos : end - start);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
      line.pop_back();
    }
    if (!line.empty()) lines.push_back(line);
    if (lines.size() > static_cast<std::size_t>(count)) {
      lines.erase(lines.begin());
    }
    if (end == std::string::npos) break;
    start = end + 1;
  }
  std::string out;
  for (const std::string& line : lines) {
    if (!out.empty()) out += "\r\n";
    out += line;
  }
  return out;
}

std::string url_host(const std::string& host) {
  if (host.empty()) return "127.0.0.1";
  if (host.front() == '[' && host.back() == ']') return host;
  return host.find(':') != std::string::npos ? "[" + host + "]" : host;
}

std::string ui_host() {
  if (g_core_host.empty() || g_core_host == "0.0.0.0") return "127.0.0.1";
  if (g_core_host == "::") return "::1";
  return g_core_host;
}

/// The desktop's preferred monospace font ("Ubuntu Mono 13" under GNOME).
/// Read once here so the terminal page can follow a font changed in the
/// system settings without the core needing a D-Bus session of its own.
std::string read_system_monospace_font() {
  GSettingsSchemaSource* source = g_settings_schema_source_get_default();
  if (source == nullptr) return {};
  GSettingsSchema* schema = g_settings_schema_source_lookup(
      source, "org.gnome.desktop.interface", TRUE);
  if (schema == nullptr) return {};
  std::string font;
  if (g_settings_schema_has_key(schema, "monospace-font-name")) {
    GSettings* settings = g_settings_new_full(schema, nullptr, nullptr);
    if (settings != nullptr) {
      gchar* value = g_settings_get_string(settings, "monospace-font-name");
      if (value != nullptr) {
        font = value;
        g_free(value);
      }
      g_object_unref(settings);
    }
  }
  g_settings_schema_unref(schema);
  return font;
}

bool start_core(const std::string& core, const std::string& web_root, int& port,
                std::string& token, std::string& client_token, bool& tls,
                std::string& surface_path, std::string& err,
                std::string& output_tail, bool& busy, int& busy_port) {
  busy = false;
  busy_port = 0;
  // The core owns the port: it uses the persisted setting or 28418.
  std::vector<std::string> args = {core, "--print-ready", "--parent-pid",
                                   std::to_string(getpid())};
  if (!web_root.empty()) {
    args.push_back("--web-root");
    args.push_back(web_root);
  }
  if (!g_core_host.empty()) {
    args.push_back("--host");
    args.push_back(g_core_host);
  }

  std::vector<char*> argv;
  argv.reserve(args.size() + 1);
  for (std::string& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
  argv.push_back(nullptr);

  int stdout_fd = -1;
  GError* error = nullptr;
  const gboolean spawned = g_spawn_async_with_pipes(
      nullptr, argv.data(), nullptr,
      static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH |
                               G_SPAWN_DO_NOT_REAP_CHILD),
      nullptr, nullptr,
      &g_core_pid, nullptr, &stdout_fd, nullptr, &error);
  if (!spawned) {
    err = std::string("cannot start molink-core: ") +
          (error != nullptr ? error->message : "unknown error");
    if (error != nullptr) g_error_free(error);
    g_core_pid = -1;
    return false;
  }

  std::string line;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool complete = false;
  // libuvcpp's console logger writes startup lines to stdout ahead of the
  // ready JSON. Stopping at the first newline parsed a log line and left the
  // shell without a core (no port, no client token, no surface).
  while (!complete && std::chrono::steady_clock::now() < deadline) {
    const size_t marker = line.find("\"event\":\"ready\"");
    if (marker != std::string::npos &&
        line.find('\n', marker) != std::string::npos) {
      complete = true;
      break;
    }
    // The core lost the port to one that is already running. Stop waiting for
    // a ready line that will never come; the caller probes and adopts it.
    const size_t busy_marker = line.find("\"event\":\"busy\"");
    if (busy_marker != std::string::npos &&
        line.find('\n', busy_marker) != std::string::npos) {
      busy = true;
      long parsed_busy_port = 0;
      if (json_number(line, "port", parsed_busy_port)) {
        busy_port = static_cast<int>(parsed_busy_port);
      }
      break;
    }
    struct pollfd descriptor;
    descriptor.fd = stdout_fd;
    descriptor.events = POLLIN;
    descriptor.revents = 0;
    const int ready = ::poll(&descriptor, 1, 200);
    if (ready <= 0) continue;
    char buffer[4096];
    const ssize_t got = ::read(stdout_fd, buffer, sizeof(buffer));
    if (got <= 0) break;
    line.append(buffer, static_cast<std::size_t>(got));
    if (line.size() > 256 * 1024) break;
  }
  if (stdout_fd >= 0) ::close(stdout_fd);
  output_tail = tail_lines(line, 5);
  // Keep only the ready JSON. nlohmann sorts keys, so the line starts with
  // "capture", not "event"; take the object containing the marker.
  {
    const size_t marker = line.find("\"event\":\"ready\"");
    if (marker != std::string::npos) {
      const size_t previous_newline = line.rfind('\n', marker);
      const size_t start = previous_newline == std::string::npos
                               ? 0
                               : previous_newline + 1;
      const size_t brace = line.find('{', start);
      const size_t end = line.find('\n', marker);
      if (brace != std::string::npos) {
        line = line.substr(brace, end == std::string::npos
                                      ? std::string::npos
                                      : end - brace);
      }
    }
  }

  long parsed_port = 0;
  if (busy) {
    err = "molink-core could not bind port " +
          std::to_string(busy_port > 0 ? busy_port : 28418) +
          ": another instance is already using it";
    return false;
  }
  if (!complete || line.empty() || line.front() != '{' ||
      !json_number(line, "port", parsed_port) ||
      !json_string(line, "token", token) ||
      !json_string(line, "client_token", client_token) || parsed_port <= 0) {
    err = "molink-core did not report a ready port and tokens";
    return false;
  }
  port = static_cast<int>(parsed_port);
  tls = line.find("\"tls\":true") != std::string::npos;
  // Set only when MOLINK_SURFACE asked the core to publish a native picture.
  json_string(line, "surface", surface_path);
  return true;
}

void stop_core() {
  if (g_core_pid <= 0) return;
  ::kill(g_core_pid, SIGTERM);
  for (int i = 0; i < 30; ++i) {
    int status = 0;
    const pid_t result = ::waitpid(g_core_pid, &status, WNOHANG);
    if (result == g_core_pid) {
      g_core_pid = -1;
      return;
    }
    ::usleep(100 * 1000);
  }
  ::kill(g_core_pid, SIGKILL);
  int status = 0;
  ::waitpid(g_core_pid, &status, 0);
  g_core_pid = -1;
}

gboolean check_core(gpointer) {
  if (g_core_pid <= 0) return G_SOURCE_CONTINUE;
  int status = 0;
  const pid_t result = ::waitpid(g_core_pid, &status, WNOHANG);
  if (result == g_core_pid) {
    g_core_pid = -1;
    std::fprintf(stderr, "moLink shell: molink-core exited (status %d)\n",
                 status);
    if (!g_smoke_done) {
      g_exit_code = 1;
      gtk_main_quit();
    }
  }
  return G_SOURCE_CONTINUE;
}

void on_destroy(GtkWidget*, gpointer) {
  // The view may be on its way out with the window; do not evaluate into it.
  g_web_view = nullptr;
  g_grab_requested = false;
  release_keyboard_grab("window destroy");
  gtk_main_quit();
}

gboolean on_quit_signal(gpointer) {
  g_grab_requested = false;
  release_keyboard_grab("quit signal");
  gtk_main_quit();
  return G_SOURCE_CONTINUE;
}

/// GtkWindow normally allocates its only child the whole content area, but
/// after a WM-driven maximize/fullscreen the WebKit view can keep its old
/// allocation (the rest of the window stays transparent). Re-allocating it
/// from the window's own allocation closes that gap.
void force_child_allocate(GtkWidget* window) {
  GtkWidget* child = gtk_bin_get_child(GTK_BIN(window));
  if (child == nullptr) return;
  // gtk_widget_get_allocation() can still report the pre-maximize size at
  // this point; the GdkWindow already has the size the WM gave us.
  int width = 0;
  int height = 0;
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window != nullptr) {
    width = gdk_window_get_width(gdk_window);
    height = gdk_window_get_height(gdk_window);
  }
  if (width <= 0 || height <= 0) {
    GtkAllocation allocation;
    gtk_widget_get_allocation(window, &allocation);
    width = allocation.width;
    height = allocation.height;
  }
  if (width <= 0 || height <= 0) return;
  GtkAllocation current;
  gtk_widget_get_allocation(child, &current);
  if (current.width == width && current.height == height) return;
  if (std::FILE* log = std::fopen("/tmp/molink-shell.log", "a")) {
    std::fprintf(log, "reallocate webview %dx%d -> %dx%d\n", current.width,
                 current.height, width, height);
    std::fclose(log);
  }
  GtkAllocation child_allocation = {0, 0, width, height};
  gtk_widget_size_allocate(child, &child_allocation);
}

void log_viewport_result(GObject* source, GAsyncResult* result, gpointer) {
  GError* error = nullptr;
  JSCValue* value = webkit_web_view_evaluate_javascript_finish(
      WEBKIT_WEB_VIEW(source), result, &error);
  if (error != nullptr) {
    g_error_free(error);
    return;
  }
  if (value != nullptr) {
    char* text = jsc_value_to_string(value);
    if (text != nullptr) {
      if (std::FILE* log = std::fopen("/tmp/molink-shell.log", "a")) {
        std::fprintf(log, "viewport %s\n", text);
        std::fclose(log);
      }
      g_free(text);
    }
    g_object_unref(value);
  }
}

gboolean log_viewport(gpointer data) {
  WebKitWebView* view = WEBKIT_WEB_VIEW(data);
  GtkWidget* toplevel = gtk_widget_get_toplevel(GTK_WIDGET(view));
  if (GTK_IS_WINDOW(toplevel)) {
    GdkWindow* gdk_window = gtk_widget_get_window(toplevel);
    GtkWidget* child = gtk_bin_get_child(GTK_BIN(toplevel));
    GtkAllocation allocation = {0, 0, 0, 0};
    if (child != nullptr) gtk_widget_get_allocation(child, &allocation);
    if (gdk_window != nullptr) {
      if (std::FILE* log = std::fopen("/tmp/molink-shell.log", "a")) {
        std::fprintf(log, "window %dx%d child %dx%d\n",
                     gdk_window_get_width(gdk_window),
                     gdk_window_get_height(gdk_window), allocation.width,
                     allocation.height);
        std::fclose(log);
      }
    }
  }
  webkit_web_view_evaluate_javascript(
      view,
      "window.innerWidth + 'x' + window.innerHeight + ' dpr=' + "
      "window.devicePixelRatio",
      -1, nullptr, nullptr, nullptr, log_viewport_result, nullptr);
  return G_SOURCE_CONTINUE;
}

void on_load_changed(WebKitWebView* view, WebKitLoadEvent event, gpointer) {
  if (event != WEBKIT_LOAD_FINISHED) return;
  g_web_view = view;
  // A reload or navigation replaces the page object, so any grab the old page
  // asked for is stale. Drop it and let the new page request one itself. The
  // first load needs no reset (and may race the page's own first request).
  if (g_page_loaded_once) {
    g_grab_requested = false;
    g_grab_defer_reason.clear();
    release_keyboard_grab("page reloaded");
  }
  g_page_loaded_once = true;
  // Tell the new page whether this shell can grab before it draws the
  // settings switch.
  publish_grab_support();
  // A window that the WM maximized before the page loaded can miss the
  // resize; reallocate once the page is up as well.
  GtkWidget* toplevel = gtk_widget_get_toplevel(GTK_WIDGET(view));
  if (GTK_IS_WINDOW(toplevel)) {
    g_timeout_add(100,
                  [](gpointer data) -> gboolean {
                    GtkWidget* window = GTK_WIDGET(data);
                    GtkWidget* child = gtk_bin_get_child(GTK_BIN(window));
                    GdkWindow* gdk_window = gtk_widget_get_window(window);
                    if (child == nullptr || gdk_window == nullptr) {
                      return G_SOURCE_REMOVE;
                    }
                    const int width = gdk_window_get_width(gdk_window);
                    const int height = gdk_window_get_height(gdk_window);
                    if (width <= 0 || height <= 1) return G_SOURCE_REMOVE;
                    // The child allocation may already be correct while the
                    // page viewport is still the pre-maximize size (the
                    // WebView was created before the WM resized the window).
                    // Allocate one pixel less and then the real size so
                    // WebKit always sees a resize after the page is loaded.
                    GtkAllocation bump = {0, 0, width, height - 1};
                    gtk_widget_size_allocate(child, &bump);
                    GtkAllocation final_allocation = {0, 0, width, height};
                    gtk_widget_size_allocate(child, &final_allocation);
                    return G_SOURCE_REMOVE;
                  },
                  toplevel);
  }
  if (!g_smoke) return;
  const char* title = webkit_web_view_get_title(view);
  std::printf("SHELL_SMOKE_OK title=%s\n", title != nullptr ? title : "");
  std::fflush(stdout);
  g_smoke_done = true;
  gtk_main_quit();
}

gboolean on_load_failed(WebKitWebView*, WebKitLoadEvent, const gchar* uri,
                        GError* error, gpointer) {
  std::fprintf(stderr, "moLink shell: failed to load %s: %s\n", uri,
               error != nullptr ? error->message : "unknown error");
  if (g_smoke) {
    std::printf("SHELL_SMOKE_FAIL %s\n", error != nullptr ? error->message : "");
    std::fflush(stdout);
    g_smoke_done = true;
    g_exit_code = 1;
    gtk_main_quit();
  }
  return FALSE;
}

gboolean on_permission_request(WebKitWebView* view,
                               WebKitPermissionRequest* request,
                               gpointer origin) {
  const char* uri = webkit_web_view_get_uri(view);
  const char* allowed = static_cast<const char*>(origin);
  if (uri != nullptr && allowed != nullptr && g_str_has_prefix(uri, allowed)) {
    webkit_permission_request_allow(request);
  } else {
    webkit_permission_request_deny(request);
  }
  return TRUE;
}

gboolean on_tls_error(WebKitWebView* view, const gchar* failing_uri,
                      GTlsCertificate* certificate, GTlsCertificateFlags,
                      gpointer) {
  if (view == nullptr || failing_uri == nullptr || certificate == nullptr) {
    return FALSE;
  }
  // The shell started this core and the user opted into LAN encryption; trust
  // its self-signed certificate for the host it was loaded from. A browser
  // without the shell still shows the normal certificate warning.
  std::string host = ui_host();
  GUri* uri = g_uri_parse(failing_uri, G_URI_FLAGS_NONE, nullptr);
  if (uri != nullptr) {
    const gchar* parsed = g_uri_get_host(uri);
    if (parsed != nullptr && *parsed != '\0') host = parsed;
    g_uri_unref(uri);
  }
  if (WebKitWebContext* context = webkit_web_view_get_context(view)) {
    webkit_web_context_allow_tls_certificate_for_host(context, certificate,
                                                      host.c_str());
    webkit_web_view_load_uri(view, failing_uri);
    return TRUE;
  }
  return FALSE;
}

gboolean on_key_press(GtkWidget* window, GdkEventKey* event, gpointer) {
  if (event->keyval == GDK_KEY_F11) {
    static bool fullscreen = false;
    fullscreen = !fullscreen;
    if (fullscreen) {
      gtk_window_fullscreen(GTK_WINDOW(window));
    } else {
      gtk_window_unfullscreen(GTK_WINDOW(window));
    }
    return TRUE;
  }
  if ((event->state & GDK_CONTROL_MASK) && (event->state & GDK_SHIFT_MASK) &&
      (event->keyval == GDK_KEY_q || event->keyval == GDK_KEY_Q)) {
    gtk_widget_destroy(window);
    return TRUE;
  }
  return FALSE;
}

gboolean smoke_timeout(gpointer) {
  if (g_smoke && !g_smoke_done) {
    std::printf("SHELL_SMOKE_FAIL timeout\n");
    std::fflush(stdout);
    g_smoke_done = true;
    g_exit_code = 1;
    gtk_main_quit();
  }
  return G_SOURCE_REMOVE;
}

}  // namespace


GtkStatusIcon* g_tray_icon = nullptr;
GtkWidget* g_tray_menu = nullptr;
GtkWidget* g_tray_show_item = nullptr;
GtkWidget* g_tray_copy_item = nullptr;
GtkWidget* g_tray_autostart_item = nullptr;
GtkWidget* g_tray_close_item = nullptr;
GtkWidget* g_tray_quit_item = nullptr;
gulong g_tray_autostart_handler = 0;
gulong g_tray_close_handler = 0;
/// Native picture window over the core's shared-memory frame surface
/// (surface_window.cpp). Defined there to keep this file about the web shell.
int run_surface_window(const std::string& path);

bool g_url_mode = false;
std::string g_url_override;
std::string g_surface_path;

std::string exe_path() {
  char buffer[4096];
  const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length <= 0) return std::string();
  buffer[length] = '\0';
  return std::string(buffer);
}

// ---------------------------------------------------------------------------
// Autostart and shell preferences
//
// The rules (Run value format, .desktop contents, close_to_tray default) live
// in shell/common/tray_settings.h and are unit-tested on Linux. This file only
// performs the filesystem writes and keeps the live values.
// ---------------------------------------------------------------------------

bool tray_uses_chinese();

std::string linux_autostart_path() {
  return (fs::path(g_get_user_config_dir()) / "autostart" / "molink.desktop")
      .string();
}

/// The executable a login autostart entry should launch. An AppImage runs from
/// a temporary mount, so /proc/self/exe would point at a path that disappears
/// on exit; $APPIMAGE is the stable file the user launched.
std::string autostart_executable() {
  const char* appimage = std::getenv("APPIMAGE");
  if (appimage != nullptr && appimage[0] != '\0') {
    std::error_code ec;
    if (fs::is_regular_file(appimage, ec)) return appimage;
  }
  return exe_path();
}

bool read_linux_autostart() {
  const std::string path = linux_autostart_path();
  std::error_code ec;
  const bool exists = fs::is_regular_file(path, ec);
  if (!exists) return false;
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  const std::string contents((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  return tray::linux_desktop_enabled(true, contents);
}

bool write_linux_autostart(bool enabled) {
  const std::string path = linux_autostart_path();
  std::error_code ec;
  if (!enabled) {
    fs::remove(path, ec);
    return !ec;
  }
  fs::create_directories(fs::path(path).parent_path(), ec);
  if (ec) return false;
  const std::string contents = tray::linux_desktop_entry(autostart_executable());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out << contents;
  return out.good();
}

std::string shell_prefs_path() {
  const std::string dir = shell_config_directory();
  return dir.empty() ? std::string() : (fs::path(dir) / "shell.conf").string();
}

tray::prefs load_shell_prefs() {
  const std::string path = shell_prefs_path();
  if (path.empty()) return tray::prefs{};
  std::ifstream in(path, std::ios::binary);
  if (!in) return tray::prefs{};
  const std::string contents((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
  return tray::parse_prefs(contents);
}

bool save_shell_prefs() {
  const std::string path = shell_prefs_path();
  if (path.empty()) return false;
  std::error_code ec;
  fs::create_directories(fs::path(path).parent_path(), ec);
  if (ec) return false;
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  out << tray::serialize_prefs(g_shell_prefs);
  return out.good();
}

/// Re-read the real OS autostart state and the local override. Called at
/// startup and after a tray menu toggle.
void refresh_tray_settings() {
  g_autostart = read_linux_autostart();
  g_shell_prefs = load_shell_prefs();
  g_close_to_tray = tray::effective_close_to_tray(
      g_autostart, g_shell_prefs.close_to_tray_set, g_shell_prefs.close_to_tray);
}

void set_linux_autostart(bool enabled) {
  if (!write_linux_autostart(enabled)) {
    shell_log("shell.tray autostart write failed enabled=%d",
              enabled ? 1 : 0);
    return;
  }
  g_autostart = enabled;
  if (!g_shell_prefs.close_to_tray_set) {
    g_close_to_tray = tray::default_close_to_tray(enabled);
  }
}

void set_close_to_tray(bool enabled) {
  tray::set_close_to_tray(g_shell_prefs, enabled);
  g_close_to_tray = enabled;
  save_shell_prefs();
}

void log_tray(const char* action) {
  shell_log("%s", tray::log_line(action, g_autostart, g_close_to_tray).c_str());
}

/// One notification, not gated by the first-time flag. Used for the
/// "running in the background" balloon and for copy failures.
void show_tray_notification(const std::string& body) {
  const gchar* title = "moLink";
  gchar* command = g_strdup_printf("notify-send -a moLink '%s' '%s'", title,
                                   body.c_str());
  GError* error = nullptr;
  if (!g_spawn_command_line_async(command, &error)) {
    if (error != nullptr) {
      shell_log("shell.tray notify failed: %s", error->message);
      g_error_free(error);
    }
  }
  g_free(command);
}

void maybe_show_tray_balloon() {
  if (g_shell_prefs.balloon_seen) return;
  tray::mark_balloon_seen(g_shell_prefs);
  save_shell_prefs();
  show_tray_notification(
      tray_uses_chinese()
          ? "已在后台运行。双击托盘图标打开主界面。"
          : "moLink is running in the background. Double-click the tray icon "
            "to open it.");
}


GtkWidget* on_create_web_view(WebKitWebView*, WebKitNavigationAction* action,
                              gpointer) {
  WebKitURIRequest* request = webkit_navigation_action_get_request(action);
  if (request == nullptr) return nullptr;
  const char* uri = webkit_uri_request_get_uri(request);
  if (uri == nullptr || !g_str_has_prefix(uri, "http://127.0.0.1:")) {
    return nullptr;
  }
  const std::string executable = exe_path();
  if (executable.empty()) return nullptr;
  char* args[] = {const_cast<char*>(executable.c_str()),
                  const_cast<char*>("--url"),
                  const_cast<char*>(uri), nullptr};
  g_spawn_async(nullptr, args, nullptr,
                static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH), nullptr, nullptr,
                nullptr, nullptr);
  return nullptr;
}

std::string find_icon() {
  if (const char* env = std::getenv("MOLINK_ICON")) {
    if (fs::is_regular_file(env)) return env;
  }
  const std::string dir = exe_dir();
  std::vector<fs::path> candidates;
  if (!dir.empty()) {
    candidates.push_back(fs::path(dir) / "molink.png");
    candidates.push_back(fs::path(dir) / "../share/icons/hicolor/256x256/apps/molink.png");
    candidates.push_back(fs::path(dir) / "../share/molink/molink.png");
    candidates.push_back("/usr/share/icons/hicolor/256x256/apps/molink.png");
    candidates.push_back(fs::path(dir) / "../../../shell/assets/icons/icon.png");
  }
  candidates.push_back("shell/assets/icons/icon.png");
  for (const fs::path& candidate : candidates) {
    std::error_code ec;
    if (fs::is_regular_file(candidate, ec)) return candidate.string();
  }
  return std::string();
}

void rounded_rect_path(cairo_t* cr, double x, double y, double w, double h,
                       double r) {
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2.0, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2.0);
  cairo_arc(cr, x + r, y + h - r, r, G_PI / 2.0, G_PI);
  cairo_arc(cr, x + r, y + r, r, G_PI, 3.0 * G_PI / 2.0);
  cairo_close_path(cr);
}

bool g_window_square = false;

/// Replace the rounded region with one covering the whole window. Resetting
/// with NULL does not reliably drop an already installed region in GTK3, so
/// a maximized window could stay clipped to its old size.
void apply_square_shape(GtkWidget* widget) {
  int width = 0;
  int height = 0;
  GdkWindow* gdk_window = gtk_widget_get_window(widget);
  if (gdk_window != nullptr) {
    width = gdk_window_get_width(gdk_window);
    height = gdk_window_get_height(gdk_window);
  }
  if (width <= 0 || height <= 0) {
    GtkAllocation allocation;
    gtk_widget_get_allocation(widget, &allocation);
    width = allocation.width;
    height = allocation.height;
  }
  if (width <= 0 || height <= 0) {
    gtk_widget_shape_combine_region(widget, nullptr);
    return;
  }
  cairo_rectangle_int_t rect = {0, 0, width, height};
  cairo_region_t* region = cairo_region_create_rectangle(&rect);
  gtk_widget_shape_combine_region(widget, region);
  cairo_region_destroy(region);
}

void apply_window_shape(GtkWidget* widget) {
  if (!gtk_widget_get_realized(widget)) return;
  // Rounded outer corners used to be installed as a shape region. Any stale
  // region clips the whole window (the maximized window kept the region from
  // its default size), which is far worse than square corners. Always cover
  // the complete window instead.
  apply_square_shape(widget);
}

gboolean on_size_allocate(GtkWidget* widget, GdkRectangle*, gpointer) {
  GdkWindow* gdk_window = gtk_widget_get_window(widget);
  const GdkWindowState state =
      gdk_window != nullptr ? gdk_window_get_state(gdk_window)
                            : static_cast<GdkWindowState>(0);
  const bool square =
      g_window_square || (state & GDK_WINDOW_STATE_MAXIMIZED) != 0 ||
      (state & GDK_WINDOW_STATE_FULLSCREEN) != 0;
  if (square) {
    apply_square_shape(widget);
  } else {
    apply_window_shape(widget);
  }
  // Every allocation, including the one produced by a maximize at startup,
  // must reach the WebView.
  force_child_allocate(widget);
  return FALSE;
}

/// A WM-driven minimise must also end in the tray. Deferred out of the state
/// event so the WM finishes the iconify before we unmap the window.
gboolean hide_iconified_idle(gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  if (window == nullptr || g_quitting) return G_SOURCE_REMOVE;
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window != nullptr &&
      (gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_ICONIFIED) != 0) {
    hide_to_tray(window);
  }
  return G_SOURCE_REMOVE;
}

gboolean on_window_state(GtkWidget* widget, GdkEventWindowState* event,
                         gpointer) {
  // A minimized window must never keep the keyboard grabbed.
  if ((event->changed_mask & GDK_WINDOW_STATE_ICONIFIED) != 0 &&
      (event->new_window_state & GDK_WINDOW_STATE_ICONIFIED) != 0) {
    release_keyboard_grab("iconified");
    if (!g_url_mode) g_idle_add(hide_iconified_idle, widget);
  }
  const GdkWindowState square_mask = static_cast<GdkWindowState>(
      GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN);
  g_window_square = (event->new_window_state & square_mask) != 0;
  if (g_window_square) {
    apply_square_shape(widget);
  } else {
    apply_window_shape(widget);
  }
  // Maximize/fullscreen can race the WebView's allocation; ask GTK to lay the
  // window and its child out again so the remote canvas fills the new size.
  GtkWidget* child = gtk_bin_get_child(GTK_BIN(widget));
  if (child != nullptr) gtk_widget_queue_resize(child);
  gtk_widget_queue_resize(widget);
  gtk_widget_queue_draw(widget);
  // Let the WM finish the configure first, then make sure the WebView covers
  // the new client area even if GTK skipped the child reallocation.
  for (guint delay : {150u, 500u}) {
    g_timeout_add(delay,
                  [](gpointer data) -> gboolean {
                    force_child_allocate(GTK_WIDGET(data));
                    return G_SOURCE_REMOVE;
                  },
                  widget);
  }
  return FALSE;
}

void show_window(GtkWidget* window) {
  gtk_widget_show(window);
  gtk_window_deiconify(GTK_WINDOW(window));
  gtk_window_present(GTK_WINDOW(window));
  // A window that was iconified by the window manager stays behind other
  // windows otherwise: present() only asks politely, and without an event
  // timestamp some WMs just flash the taskbar entry.
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window != nullptr) {
    gdk_window_raise(gdk_window);
    gdk_window_focus(gdk_window, GDK_CURRENT_TIME);
  }
}

/// Every place a running shell may have put its socket, most preferred
/// first. A desktop shortcut can start the shell with a different (or empty)
/// XDG_RUNTIME_DIR than the copy already in the tray, and then the two
/// processes never see each other: the second one starts a core, fails to
/// bind the port, and exits without raising the window - which reads as
/// "minimize it and it can never be opened again".
std::vector<std::string> instance_socket_candidates() {
  std::vector<std::string> paths;
  const char* runtime = std::getenv("XDG_RUNTIME_DIR");
  if (runtime != nullptr && runtime[0] != '\0' &&
      ::access(runtime, W_OK) == 0) {
    paths.push_back(std::string(runtime) + "/molink-shell.sock");
  }
  const std::string fallback =
      "/tmp/molink-shell-" + std::to_string(::getuid()) + ".sock";
  if (paths.empty() || paths.front() != fallback) paths.push_back(fallback);
  return paths;
}

std::string instance_socket_path() { return instance_socket_candidates().front(); }

int connect_instance(const std::string& path) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
    return fd;
  }
  ::close(fd);
  return -1;
}

gboolean on_instance_accept(GIOChannel*, GIOCondition, gpointer) {
  const int fd = ::accept(g_instance_fd, nullptr, nullptr);
  bool show = false;
  if (fd >= 0) {
    char buffer[32] = {};
    const ssize_t got = ::read(fd, buffer, sizeof(buffer) - 1);
    if (got > 0) show = std::strncmp(buffer, "show", 4) == 0;
    ::close(fd);
  }
  // A --tray launch must stay silent even when another instance owns the
  // socket: it asks for nothing and exits.
  if (show && g_main_window != nullptr) show_window(g_main_window);
  return G_SOURCE_CONTINUE;
}

/// Returns true when this process owns the instance socket. Sets
/// @p already_running when another shell owns it; @p request_show asks that
/// instance to bring its window forward (a login launch with --tray does not).
bool claim_instance_socket(const std::string& path, bool& already_running,
                           bool request_show) {
  already_running = false;
  // Before claiming anything, look for a shell in every location one could
  // have used. The environment a shortcut launches us with is not guaranteed
  // to match the instance already in the tray.
  for (const std::string& candidate : instance_socket_candidates()) {
    const int running = connect_instance(candidate);
    if (running < 0) continue;
    if (request_show) {
      const ssize_t sent = ::write(running, "show\n", 5);
      (void)sent;
    }
    ::close(running);
    already_running = true;
    return false;
  }
  for (int attempt = 0; attempt < 2; ++attempt) {
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
      if (::listen(fd, 4) != 0) {
        ::close(fd);
        return false;
      }
      ::chmod(path.c_str(), 0600);
      g_instance_fd = fd;
      g_instance_path = path;
      GIOChannel* channel = g_io_channel_unix_new(fd);
      g_io_add_watch(channel, G_IO_IN, on_instance_accept, nullptr);
      g_io_channel_unref(channel);
      return true;
    }

    const int error = errno;
    ::close(fd);
    if (error != EADDRINUSE) return false;

    const int client = connect_instance(path);
    if (client >= 0) {
      if (request_show) {
        const ssize_t sent = ::write(client, "show\n", 5);
        (void)sent;
      }
      ::close(client);
      already_running = true;
      return false;
    }
    // A killed shell can leave the socket file behind; it is not in use, so
    // remove it and retry the bind once.
    ::unlink(path.c_str());
  }
  return false;
}

void cleanup_instance_socket() {
  if (g_instance_fd >= 0) {
    ::close(g_instance_fd);
    g_instance_fd = -1;
  }
  if (!g_instance_path.empty()) ::unlink(g_instance_path.c_str());
}

void hide_to_tray(GtkWidget* window) {
  gtk_widget_hide(window);
  if (g_tray_icon != nullptr) gtk_status_icon_set_visible(g_tray_icon, TRUE);
  maybe_show_tray_balloon();
  log_tray("hide");
}

/// Read the device id from the core the shell is attached to and put it on the
/// clipboard. The tray menu cannot run page JavaScript, so it asks the same
/// loopback endpoint the page uses.
void copy_device_id() {
  const bool zh = tray_uses_chinese();
  std::string body;
  std::string id;
  if (g_active_port > 0 && core_http_get(g_active_port, "/api/device", body)) {
    json_string(body, "device_id", id);
  }
  if (id.empty()) {
    show_tray_notification(zh ? "设备 ID 尚未就绪。" : "The device ID is not ready yet.");
    return;
  }
  GtkClipboard* clipboard = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
  if (clipboard == nullptr) return;
  gtk_clipboard_set_text(clipboard, id.c_str(), -1);
  gtk_clipboard_store(clipboard);
  show_tray_notification(zh ? "已复制设备 ID" : "Device ID copied");
}

/// Exit is always a real exit. An autostart entry survives it, so warn once
/// before ending a process the next login will recreate.
bool confirm_tray_quit() {
  if (!g_autostart) return true;
  const bool zh = tray_uses_chinese();
  GtkWidget* dialog = gtk_message_dialog_new(
      g_main_window != nullptr ? GTK_WINDOW(g_main_window) : nullptr,
      GTK_DIALOG_MODAL, GTK_MESSAGE_INFO, GTK_BUTTONS_OK_CANCEL, "%s",
      zh ? "moLink 已设为开机自启。退出只结束本次运行，下次开机仍会自启。\n\n仍要退出吗？"
         : "moLink starts automatically at login. Quitting ends this session, "
           "but it will still start at the next login.\n\nQuit anyway?");
  const gint response = gtk_dialog_run(GTK_DIALOG(dialog));
  gtk_widget_destroy(dialog);
  return response == GTK_RESPONSE_OK;
}

void request_quit() {
  if (g_quitting) return;
  if (!confirm_tray_quit()) return;
  log_tray("quit");
  g_quitting = true;
  gtk_main_quit();
}

/// The page's window close and the WM close button share this rule.
void handle_close_request(GtkWidget* window) {
  if (g_url_mode) {
    gtk_widget_destroy(window);
    return;
  }
  if (g_quitting) {
    gtk_widget_destroy(window);
    return;
  }
  if (g_close_to_tray) {
    hide_to_tray(window);
    return;
  }
  log_tray("quit");
  g_quitting = true;
  gtk_widget_destroy(window);
}

/// The page mirrors its language into the core's ui.json; the native tray
/// cannot read the WebView's localStorage. Fall back to the environment
/// language when the file (or the key) is missing.
bool tray_uses_chinese() {
  gchar* path = g_build_filename(g_get_user_config_dir(), "molink", "ui.json",
                                 nullptr);
  gchar* contents = nullptr;
  gsize length = 0;
  bool found = false;
  bool chinese = false;
  if (g_file_get_contents(path, &contents, &length, nullptr) &&
      contents != nullptr) {
    const std::string body(contents, length);
    const std::string key = "\"language\"";
    const std::size_t pos = body.find(key);
    if (pos != std::string::npos) {
      const std::size_t colon = body.find(':', pos + key.size());
      const std::size_t quote =
          colon == std::string::npos ? std::string::npos
                                     : body.find('"', colon + 1);
      if (quote != std::string::npos) {
        const std::size_t end = body.find('"', quote + 1);
        if (end != std::string::npos) {
          const std::string language = body.substr(quote + 1, end - quote - 1);
          chinese = language.rfind("zh", 0) == 0;
          found = !language.empty();
        }
      }
    }
  }
  g_free(contents);
  g_free(path);
  if (found) return chinese;
  const char* lang = std::getenv("LANGUAGE");
  if (lang == nullptr || *lang == '\0') lang = std::getenv("LC_ALL");
  if (lang == nullptr || *lang == '\0') lang = std::getenv("LANG");
  return lang != nullptr && std::strncmp(lang, "zh", 2) == 0;
}

void on_menu_autostart(GtkCheckMenuItem* item, gpointer);
void on_menu_close_to_tray(GtkCheckMenuItem* item, gpointer);

void apply_tray_language() {
  const bool zh = tray_uses_chinese();
  if (g_tray_show_item != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(g_tray_show_item),
                            zh ? "显示 moLink" : "Show moLink");
  }
  if (g_tray_copy_item != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(g_tray_copy_item),
                            zh ? "复制设备 ID" : "Copy device ID");
  }
  if (g_tray_autostart_item != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(g_tray_autostart_item),
                            zh ? "开机自启" : "Start at login");
    // Setting the state emits "toggled"; block the handler so a language
    // refresh does not rewrite the preference.
    if (g_tray_autostart_handler != 0) {
      g_signal_handler_block(g_tray_autostart_item,
                             g_tray_autostart_handler);
    }
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g_tray_autostart_item),
                                   g_autostart ? TRUE : FALSE);
    if (g_tray_autostart_handler != 0) {
      g_signal_handler_unblock(g_tray_autostart_item,
                               g_tray_autostart_handler);
    }
  }
  if (g_tray_close_item != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(g_tray_close_item),
                            zh ? "关闭窗口时隐藏到托盘"
                               : "Close window to tray");
    if (g_tray_close_handler != 0) {
      g_signal_handler_block(g_tray_close_item, g_tray_close_handler);
    }
    gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(g_tray_close_item),
                                   g_close_to_tray ? TRUE : FALSE);
    if (g_tray_close_handler != 0) {
      g_signal_handler_unblock(g_tray_close_item, g_tray_close_handler);
    }
  }
  if (g_tray_quit_item != nullptr) {
    gtk_menu_item_set_label(GTK_MENU_ITEM(g_tray_quit_item),
                            zh ? "退出" : "Quit");
  }
}

void on_tray_activate(GtkStatusIcon*, gpointer data) {
  log_tray("show");
  show_window(GTK_WIDGET(data));
}

void on_tray_popup(GtkStatusIcon* icon, guint button, guint time, gpointer) {
  if (g_tray_menu == nullptr) return;
  apply_tray_language();
  gtk_menu_popup(GTK_MENU(g_tray_menu), nullptr, nullptr,
                 gtk_status_icon_position_menu, icon, button, time);
}

void on_menu_show(GtkMenuItem*, gpointer data) {
  log_tray("show");
  show_window(GTK_WIDGET(data));
}

void on_menu_copy_id(GtkMenuItem*, gpointer) { copy_device_id(); }

void on_menu_autostart(GtkCheckMenuItem* item, gpointer) {
  set_linux_autostart(gtk_check_menu_item_get_active(item) != FALSE);
  apply_tray_language();
}

void on_menu_close_to_tray(GtkCheckMenuItem* item, gpointer) {
  set_close_to_tray(gtk_check_menu_item_get_active(item) != FALSE);
  apply_tray_language();
}

void on_menu_quit(GtkMenuItem*, gpointer) { request_quit(); }

gboolean on_delete_event(GtkWidget* window, GdkEvent*, gpointer) {
  if (g_url_mode) return FALSE;
  if (g_quitting) return FALSE;
  if (g_close_to_tray) {
    hide_to_tray(window);
    return TRUE;
  }
  log_tray("quit");
  g_quitting = true;
  return FALSE;
}

void setup_tray(GtkWidget* window) {
  const std::string icon = find_icon();
  if (!icon.empty()) {
    g_tray_icon = gtk_status_icon_new_from_file(icon.c_str());
  } else {
    g_tray_icon = gtk_status_icon_new_from_stock(GTK_STOCK_NETWORK);
  }
  gtk_status_icon_set_tooltip_text(g_tray_icon, "moLink");
  gtk_status_icon_set_title(g_tray_icon, "moLink");
  gtk_status_icon_set_visible(g_tray_icon, TRUE);

  g_tray_menu = gtk_menu_new();
  g_tray_show_item = gtk_menu_item_new_with_label("Show moLink");
  g_tray_copy_item = gtk_menu_item_new_with_label("Copy device ID");
  g_tray_autostart_item = gtk_check_menu_item_new_with_label("Start at login");
  g_tray_close_item =
      gtk_check_menu_item_new_with_label("Close window to tray");
  g_tray_quit_item = gtk_menu_item_new_with_label("Quit");
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu), g_tray_show_item);
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu), g_tray_copy_item);
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu),
                        gtk_separator_menu_item_new());
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu), g_tray_autostart_item);
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu), g_tray_close_item);
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu),
                        gtk_separator_menu_item_new());
  gtk_menu_shell_append(GTK_MENU_SHELL(g_tray_menu), g_tray_quit_item);
  apply_tray_language();
  g_signal_connect(g_tray_show_item, "activate", G_CALLBACK(on_menu_show),
                   window);
  g_signal_connect(g_tray_copy_item, "activate", G_CALLBACK(on_menu_copy_id),
                   nullptr);
  g_tray_autostart_handler =
      g_signal_connect(g_tray_autostart_item, "toggled",
                       G_CALLBACK(on_menu_autostart), nullptr);
  g_tray_close_handler =
      g_signal_connect(g_tray_close_item, "toggled",
                       G_CALLBACK(on_menu_close_to_tray), nullptr);
  g_signal_connect(g_tray_quit_item, "activate", G_CALLBACK(on_menu_quit),
                   nullptr);
  gtk_widget_show_all(g_tray_menu);

  g_signal_connect(g_tray_icon, "activate", G_CALLBACK(on_tray_activate), window);
  g_signal_connect(g_tray_icon, "popup-menu", G_CALLBACK(on_tray_popup), window);
}

gboolean drag_out_cleanup_cb(gpointer data) {
  auto* state = static_cast<DragOutState*>(data);
  state->cleanup_source = 0;
  std::error_code ec;
  fs::remove_all(state->dir, ec);
  if (g_drag_out == state) g_drag_out = nullptr;
  delete state;
  return G_SOURCE_REMOVE;
}

void schedule_drag_out_cleanup(DragOutState* state, guint seconds) {
  if (state == nullptr || state->cleanup_source != 0) return;
  state->cleanup_source =
      g_timeout_add_seconds(seconds, drag_out_cleanup_cb, state);
}

/// Fills the selection for every format the drag source advertises.
void on_drag_data_get(GtkWidget*, GdkDragContext*, GtkSelectionData* data,
                      guint info, guint, gpointer) {
  DragOutState* state = g_drag_out;
  if (state == nullptr) return;
  if (info == 0) {
    std::vector<char*> uris;
    uris.reserve(state->uris.size() + 1);
    for (const std::string& uri : state->uris) {
      uris.push_back(const_cast<char*>(uri.c_str()));
    }
    uris.push_back(nullptr);
    gtk_selection_data_set_uris(data, uris.data());
  } else if (info == 2) {
    // Nautilus also understands this; a plain uri-list is the fallback.
    gtk_selection_data_set_text(data, state->copied.c_str(), -1);
  } else {
    gtk_selection_data_set_text(data, state->plain.c_str(), -1);
  }
}

gboolean on_drag_failed(GtkWidget*, GdkDragContext*, GtkDragResult, gpointer) {
  // A cancelled drag is not an error: keep the cache around long enough for
  // the user to try again, then let the cleanup timer remove it.
  schedule_drag_out_cleanup(g_drag_out, 300);
  return FALSE;
}

void on_drag_end(GtkWidget*, GdkDragContext* context, gpointer) {
  DragOutState* state = g_drag_out;
  if (state == nullptr) return;
  const GdkDragAction action = gdk_drag_context_get_selected_action(context);
  const bool copied =
      action == GDK_ACTION_COPY || action == GDK_ACTION_MOVE ||
      action == GDK_ACTION_LINK;
  schedule_drag_out_cleanup(state, copied ? 60 : 300);
}

/// Removes cache folders left behind by an earlier crash or a killed shell.
/// Only molink's own dragout root is touched.
void prune_stale_drag_out() {
  std::vector<std::string> roots;
  const char* cache = g_get_user_cache_dir();
  if (cache != nullptr && *cache != '\0') {
    roots.push_back((fs::path(cache) / "molink" / "dragout").string());
  }
  const char* home = g_get_home_dir();
  if (home != nullptr && *home != '\0') {
    roots.push_back((fs::path(home) / ".cache" / "molink" / "dragout").string());
  }
  const auto now = fs::file_time_type::clock::now();
  for (const std::string& root : roots) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) continue;
    for (const auto& entry : fs::directory_iterator(root, ec)) {
      if (ec) break;
      std::error_code age_ec;
      const auto written = fs::last_write_time(entry.path(), age_ec);
      if (age_ec) continue;
      if (now - written > std::chrono::hours(1)) {
        std::error_code remove_ec;
        fs::remove_all(entry.path(), remove_ec);
      }
    }
  }
}

/// Parses `{"dir": "...", "paths": ["..."]}` from the bridge and starts the
/// GTK drag. The JSON is parsed with JSC so no extra dependency is needed.
void start_drag_out(JSCContext* context, const std::string& json) {
  if (context == nullptr || json.empty()) return;
  JSCValue* root = jsc_value_new_from_json(context, json.c_str());
  if (root == nullptr || !jsc_value_is_object(root)) {
    if (root != nullptr) g_object_unref(root);
    g_printerr("moLink shell: drag-out payload is not an object\n");
    return;
  }
  JSCValue* dir_value = jsc_value_object_get_property(root, "dir");
  JSCValue* paths_value = jsc_value_object_get_property(root, "paths");
  std::string dir;
  if (dir_value != nullptr && jsc_value_is_string(dir_value)) {
    char* text = jsc_value_to_string(dir_value);
    if (text != nullptr) dir = text;
    g_free(text);
  }
  std::vector<std::string> paths;
  if (paths_value != nullptr && jsc_value_is_array(paths_value)) {
    JSCValue* length_value =
        jsc_value_object_get_property(paths_value, "length");
    const int length = length_value != nullptr
                           ? jsc_value_to_int32(length_value)
                           : 0;
    if (length_value != nullptr) g_object_unref(length_value);
    for (int index = 0; index < length; ++index) {
      JSCValue* item = jsc_value_object_get_property_at_index(paths_value,
                                                              index);
      if (item == nullptr) continue;
      if (jsc_value_is_string(item)) {
        char* text = jsc_value_to_string(item);
        if (text != nullptr && *text != '\0') paths.emplace_back(text);
        g_free(text);
      }
      g_object_unref(item);
    }
  }
  if (paths_value != nullptr) g_object_unref(paths_value);
  if (dir_value != nullptr) g_object_unref(dir_value);
  g_object_unref(root);

  if (paths.empty()) {
    g_printerr("moLink shell: drag-out without files\n");
    return;
  }
  GtkWidget* window = g_main_window;
  if (window == nullptr) return;

  auto* state = new DragOutState();
  state->dir = dir;
  for (const std::string& path : paths) {
    GError* error = nullptr;
    gchar* uri = g_filename_to_uri(path.c_str(), nullptr, &error);
    if (uri == nullptr) {
      g_printerr("moLink shell: drag-out path %s: %s\n", path.c_str(),
                 error != nullptr ? error->message : "invalid path");
      if (error != nullptr) g_error_free(error);
      continue;
    }
    state->uris.emplace_back(uri);
    g_free(uri);
  }
  if (state->uris.empty()) {
    delete state;
    return;
  }
  for (std::size_t index = 0; index < state->uris.size(); ++index) {
    if (index != 0) {
      state->plain += "\n";
      state->copied += "\n";
    }
    state->plain += state->uris[index];
    if (index == 0) state->copied += "copy\n";
    state->copied += state->uris[index];
  }

  g_drag_out = state;

  GdkDisplay* display = gtk_widget_get_display(window);
  GdkSeat* seat = gdk_display_get_default_seat(display);
  GdkDevice* pointer = seat != nullptr ? gdk_seat_get_pointer(seat) : nullptr;
  gint pointer_x = 0;
  gint pointer_y = 0;
  if (pointer != nullptr) {
    gdk_device_get_position(pointer, nullptr, &pointer_x, &pointer_y);
  }
  gint origin_x = 0;
  gint origin_y = 0;
  GdkWindow* gdk_window = gtk_widget_get_window(window);
  if (gdk_window != nullptr) {
    gdk_window_get_origin(gdk_window, &origin_x, &origin_y);
  }

  GdkDragContext* drag = gtk_drag_begin_with_coordinates(
      window, gtk_drag_source_get_target_list(window), GDK_ACTION_COPY, 1,
      nullptr, pointer_x - origin_x, pointer_y - origin_y);
  if (drag == nullptr) {
    g_printerr("moLink shell: drag-out did not start\n");
    schedule_drag_out_cleanup(state, 300);
    return;
  }

  GdkPixbuf* icon = gdk_pixbuf_new_from_file_at_size(paths[0].c_str(), 48, 48,
                                                     nullptr);
  if (icon != nullptr) {
    gtk_drag_set_icon_pixbuf(drag, icon, 8, 8);
    g_object_unref(icon);
  } else {
    const gboolean is_dir =
        g_file_test(paths[0].c_str(), G_FILE_TEST_IS_DIR) != FALSE;
    gtk_drag_set_icon_name(drag, is_dir ? "folder" : "text-x-generic", 0, 0);
  }
  // drag-data-get lives on the source widget (connected once in main), not on
  // the GdkDragContext; connecting it here is a GLib critical and never fires.
  g_printerr("moLink shell: drag-out started with %zu file(s)\n",
             state->uris.size());
}

/// Opens the same directory the core writes diagnostics into. The page only
/// sends the command name, never a path: resolving it here keeps a remote or
/// compromised page from asking the shell to open an arbitrary location.
void open_log_directory(GtkWidget* window) {
  std::string dir;
  const char* xdg = std::getenv("XDG_DATA_HOME");
  const char* home = std::getenv("HOME");
  if (xdg != nullptr && xdg[0] != '\0') {
    dir = std::string(xdg) + "/molink/logs";
  } else if (home != nullptr && home[0] != '\0') {
    dir = std::string(home) + "/.local/share/molink/logs";
  } else {
    dir = "/tmp/molink/logs";
  }
  std::error_code ec;
  fs::create_directories(dir, ec);
  gchar* uri = g_filename_to_uri(dir.c_str(), nullptr, nullptr);
  if (uri != nullptr) {
    gtk_show_uri_on_window(GTK_WINDOW(window), uri, GDK_CURRENT_TIME, nullptr);
    g_free(uri);
  }
}

/// JSON-quotes an arbitrary filesystem path for an evaluate_javascript()
/// payload. A path may contain quotes, backslashes or control characters;
/// building the script with raw %s would break the page's JS.
std::string json_string(const std::string& text) {
  std::string out;
  out.reserve(text.size() + 2);
  out.push_back('"');
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (ch < 0x20) {
          char escaped[8];
          std::snprintf(escaped, sizeof escaped, "\\u%04x", ch);
          out += escaped;
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  out.push_back('"');
  return out;
}

/// Sends the folder the native chooser picked back to the page. Cancelling
/// dispatches nothing, so the page never sees an empty path.
gboolean on_directory_chosen(GtkDialog* dialog, gint response, gpointer) {
  if (response == GTK_RESPONSE_ACCEPT) {
    gchar* folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dialog));
    if (folder != nullptr && *folder != '\0') {
      const std::string quoted = json_string(folder);
      gchar* script = g_strdup_printf(
          "window.dispatchEvent(new CustomEvent('molink-directory',"
          "{detail:%s}))",
          quoted.c_str());
      shell_eval_js(script);
      g_free(script);
    }
    g_free(folder);
  }
  gtk_widget_destroy(GTK_WIDGET(dialog));
  return FALSE;
}

/// WebKitGTK has neither the File System Access API nor a working
/// `<input webkitdirectory>` (it degrades to a file dialog). The shell owns a
/// real GTK folder chooser instead; the chosen absolute path goes back as the
/// `molink-directory` DOM event.
void pick_directory(GtkWidget* window) {
  if (window == nullptr) return;
  // An active X11 keyboard grab would keep the modal dialog from getting
  // key events; release it first (focus loss would do this anyway).
  release_keyboard_grab("directory dialog");
  GtkWidget* dialog = gtk_file_chooser_dialog_new(
      "选择目录", GTK_WINDOW(window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
      "取消", GTK_RESPONSE_CANCEL, "选择", GTK_RESPONSE_ACCEPT, nullptr);
  gtk_window_set_modal(GTK_WINDOW(dialog), TRUE);
  gtk_window_set_transient_for(GTK_WINDOW(dialog), GTK_WINDOW(window));
  const char* home = g_get_home_dir();
  if (home != nullptr && *home != '\0') {
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dialog), home);
  }
  g_signal_connect(dialog, "response", G_CALLBACK(on_directory_chosen),
                   nullptr);
  gtk_widget_show(dialog);
}

void on_script_message(WebKitUserContentManager*, WebKitJavascriptResult* result,
                       gpointer data) {
  GtkWidget* window = GTK_WIDGET(data);
  JSCValue* value = webkit_javascript_result_get_js_value(result);
  if (value == nullptr || !jsc_value_is_string(value)) return;
  char* raw = jsc_value_to_string(value);
  const std::string action = raw != nullptr ? raw : "";
  g_free(raw);
  if (action == "grab-keyboard") {
    grab_keyboard(window);
  } else if (action == "release-keyboard") {
    g_grab_requested = false;
    g_grab_defer_reason.clear();
    release_keyboard_grab("page request");
  } else if (action.rfind("grab-surface:", 0) == 0) {
    apply_grab_surface(action.substr(std::strlen("grab-surface:")));
  } else if (action == "pick-directory") {
    pick_directory(window);
  } else if (action == "minimize") {
    // Minimising always lives in the tray, regardless of the close setting.
    // A secondary (`--url`) window normally has no tray icon because it is
    // transient; create one the first time it is hidden so the user can always
    // bring the still-running session back.
    if (g_url_mode && g_tray_icon == nullptr) setup_tray(window);
    hide_to_tray(window);
  } else if (action == "maximize") {
    if (gtk_window_is_maximized(GTK_WINDOW(window))) {
      gtk_window_unmaximize(GTK_WINDOW(window));
    } else {
      gtk_window_maximize(GTK_WINDOW(window));
    }
  } else if (action == "fullscreen-on") {
    gtk_window_fullscreen(GTK_WINDOW(window));
  } else if (action == "fullscreen-off") {
    gtk_window_unfullscreen(GTK_WINDOW(window));
  } else if (action == "fullscreen") {
    GdkWindow* gdk_window = gtk_widget_get_window(window);
    const bool fullscreen =
        gdk_window != nullptr &&
        (gdk_window_get_state(gdk_window) & GDK_WINDOW_STATE_FULLSCREEN) != 0;
    if (fullscreen) {
      gtk_window_unfullscreen(GTK_WINDOW(window));
    } else {
      gtk_window_fullscreen(GTK_WINDOW(window));
    }
  } else if (action.rfind("open-folder:", 0) == 0) {
    // Settings -> 存储位置 -> 打开文件夹. The path comes from the page, which
    // got it from the local core's /api/settings, so it is this machine's.
    const std::string path = action.substr(std::strlen("open-folder:"));
    gchar* uri = path.empty() ? nullptr
                              : g_filename_to_uri(path.c_str(), nullptr, nullptr);
    if (uri != nullptr) {
      gtk_show_uri_on_window(GTK_WINDOW(window), uri, GDK_CURRENT_TIME,
                             nullptr);
      g_free(uri);
    }
  } else if (action.rfind("open-url:", 0) == 0 ||
             action.rfind("update-url:", 0) == 0) {
    // Linux packages need the user's package manager, so both actions open
    // the download in the system browser.
    const std::size_t colon = action.find(':');
    const std::string url = action.substr(colon + 1);
    if (!url.empty()) {
      gtk_show_uri_on_window(GTK_WINDOW(window), url.c_str(),
                             GDK_CURRENT_TIME, nullptr);
    }
  } else if (action == "open-log-dir") {
    open_log_directory(window);
  } else if (action == "close") {
    handle_close_request(window);
  } else if (action == "drag") {
    GdkDisplay* display = gtk_widget_get_display(window);
    GdkSeat* seat = gdk_display_get_default_seat(display);
    GdkDevice* pointer = gdk_seat_get_pointer(seat);
    gint x = 0;
    gint y = 0;
    gdk_device_get_position(pointer, nullptr, &x, &y);
    gtk_window_begin_move_drag(GTK_WINDOW(window), 1, x, y, GDK_CURRENT_TIME);
  } else if (action == "resize-top" || action == "resize-bottom" ||
             action == "resize-left" || action == "resize-right" ||
             action == "resize-tl" || action == "resize-tr" ||
             action == "resize-bl" || action == "resize-br") {
    GdkWindowEdge edge = GDK_WINDOW_EDGE_NORTH_WEST;
    if (action == "resize-top") edge = GDK_WINDOW_EDGE_NORTH;
    else if (action == "resize-bottom") edge = GDK_WINDOW_EDGE_SOUTH;
    else if (action == "resize-left") edge = GDK_WINDOW_EDGE_WEST;
    else if (action == "resize-right") edge = GDK_WINDOW_EDGE_EAST;
    else if (action == "resize-tr") edge = GDK_WINDOW_EDGE_NORTH_EAST;
    else if (action == "resize-bl") edge = GDK_WINDOW_EDGE_SOUTH_WEST;
    else if (action == "resize-br") edge = GDK_WINDOW_EDGE_SOUTH_EAST;
    GdkDisplay* display = gtk_widget_get_display(window);
    GdkSeat* seat = gdk_display_get_default_seat(display);
    GdkDevice* pointer = gdk_seat_get_pointer(seat);
    gint x = 0;
    gint y = 0;
    gdk_device_get_position(pointer, nullptr, &x, &y);
    gtk_window_begin_resize_drag(GTK_WINDOW(window), edge, 1, x, y,
                                 GDK_CURRENT_TIME);
  } else if (action.rfind("drag-out:", 0) == 0) {
    start_drag_out(jsc_value_get_context(value), action.substr(9));
  } else if (action == "quit") {
    request_quit();
  }
}

/// Decides where a started download lands: the user's Downloads folder, with
/// the name the page asked for. WebKit emits this per download after the
/// context's download-started, and its suggested_filename is the only place
/// the <a download> name survives for the drawer's blob: URLs (their URI
/// response carries no filename). Without a handler WebKit silently
/// overwrites an existing file of the same name.
void on_download_decide_destination(WebKitDownload* download,
                                    const gchar* suggested, gpointer) {
  // The name comes from the remote machine, so keep only its last component:
  // a name like "../../x" must not escape the Downloads folder.
  gchar* base = g_path_get_basename(suggested != nullptr && *suggested != '\0'
                                        ? suggested
                                        : "molink-download");
  // XDG may name a Downloads folder that does not exist; WebKit refuses a
  // destination whose parent is missing, so fall back to the home directory.
  const gchar* downloads = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
  if (downloads == nullptr || *downloads == '\0' ||
      !g_file_test(downloads, G_FILE_TEST_IS_DIR)) {
    downloads = g_get_home_dir();
  }
  gchar* dir = g_strdup(downloads != nullptr ? downloads : "/tmp");
  // Number collisions before the extension ("notes (1).txt"), like a browser.
  gchar* stem = g_strdup(base);
  gchar* extension = nullptr;
  gchar* dot = g_strrstr(stem, ".");
  if (dot != nullptr && dot != stem && dot[1] != '\0') {
    *dot = '\0';
    extension = dot + 1;
  }
  gchar* dest = g_build_filename(dir, base, nullptr);
  for (int suffix = 1; suffix < 1000 && g_file_test(dest, G_FILE_TEST_EXISTS);
       ++suffix) {
    g_free(dest);
    gchar* numbered = extension != nullptr
                          ? g_strdup_printf("%s (%d).%s", stem, suffix, extension)
                          : g_strdup_printf("%s (%d)", stem, suffix);
    dest = g_build_filename(dir, numbered, nullptr);
    g_free(numbered);
  }
  g_free(stem);
  webkit_download_set_destination(download, dest);
  std::fprintf(stderr, "download -> %s\n", dest);
  g_free(dest);
  g_free(base);
  g_free(dir);
}

/// The context reports every download here; hook the per-download signal that
/// carries the suggested filename.
void on_download_started(WebKitWebContext*, WebKitDownload* download, gpointer) {
  g_signal_connect(download, "decide-destination",
                   G_CALLBACK(on_download_decide_destination), nullptr);
}

/// A startup failure happens before there is a main window, so the dialog is
/// its own GTK window. The secondary text carries the captured core output
/// and the actionable hint; a one-line message was undiagnosable in the field.
void show_startup_error(const std::string& primary,
                        const std::string& detail) {
  GtkWidget* dialog = gtk_message_dialog_new(
      nullptr, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s",
      primary.c_str());
  gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(dialog), "%s",
                                           detail.c_str());
  gtk_dialog_run(GTK_DIALOG(dialog));
  gtk_widget_destroy(dialog);
}

int main(int argc, char** argv) {
  bool silent_update = false;
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--smoke-test") == 0) {
      g_smoke = true;
    } else if (std::strcmp(argv[i], "--silent-update") == 0) {
      silent_update = true;
    } else if (std::strcmp(argv[i], "--url") == 0 && i + 1 < argc) {
      g_url_override = argv[++i];
    } else if (std::strcmp(argv[i], "--host") == 0 && i + 1 < argc) {
      g_core_host = argv[++i];
    } else if (std::strcmp(argv[i], "--surface") == 0 && i + 1 < argc) {
      g_surface_path = argv[++i];
    } else if (std::strcmp(argv[i], "--tray") == 0) {
      // Login launch: keep the core and tray, do not map the main window.
      g_start_hidden = true;
    }
  }
  g_url_mode = !g_url_override.empty();

  if (silent_update) {
    // Headless update for scripts and schedulers: run the core's documented
    // --update path and return its exit code (0/2/3/4/5).
    const std::string core = find_core();
    if (core.empty()) {
      std::fprintf(stderr,
                   "moLink shell: molink-core not found; set MOLINK_CORE\n");
      return 1;
    }
    const pid_t pid = fork();
    if (pid < 0) {
      std::fprintf(stderr, "moLink shell: could not start molink-core\n");
      return 1;
    }
    if (pid == 0) {
      execl(core.c_str(), core.c_str(), "--update", "--restart",
            static_cast<char*>(nullptr));
      _exit(127);
    }
    int status = 0;
    pid_t waited = -1;
    do {
      waited = waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
  }

  if (!g_url_mode && !g_smoke && g_surface_path.empty()) {
    const std::string instance_path = instance_socket_path();
    bool already_running = false;
    // --tray must not bring an existing window forward; it exits silently.
    if (!claim_instance_socket(instance_path, already_running,
                               !g_start_hidden)) {
      if (already_running) return 0;
      std::fprintf(stderr,
                   "moLink shell: could not create the single-instance socket "
                   "at %s; starting anyway\n",
                   instance_path.c_str());
    } else {
      std::atexit(cleanup_instance_socket);
    }
  }

  gtk_init(&argc, &argv);
  refresh_tray_settings();

  if (!g_surface_path.empty()) {
    // A native picture window for the core's frame surface: no WebView is
    // involved in the picture path at all.
    return run_surface_window(g_surface_path);
  }

  std::string url;
  if (g_url_mode) {
    url = g_url_override;
  } else {
    int port = 0;
    std::string token;
    std::string client_token;
    std::string surface_path;
    bool tls = false;
    std::string error;
    // Probe before spawning: the moLinkSession service (or its helper) keeps a
    // core resident in the user session, and a second one cannot bind the
    // same port. A reused core stays owned by its supervisor; stop_core()
    // only ever sees the pid this shell spawned.
    running_core running;
    if (find_running_core(running)) {
      port = running.port;
      token = running.token;
      client_token = running.client_token;
      tls = running.tls;
      shell_log("shell: reusing core port=%d pid=%ld (started outside this "
                "shell)", port, running.pid);
    } else {
      const std::string core = find_core();
      if (core.empty()) {
        std::fprintf(stderr,
                     "moLink shell: molink-core not found; set MOLINK_CORE or "
                     "build backend/\n");
        return 1;
      }
      const std::string web_root = find_web_root();
      if (web_root.empty()) {
        std::fprintf(stderr,
                     "moLink shell: frontend/dist not found; run pnpm build in "
                     "frontend/\n");
        return 1;
      }
      std::string output_tail;
      bool busy = false;
      int busy_port = 0;
      if (!start_core(core, web_root, port, token, client_token, tls,
                      surface_path, error, output_tail, busy, busy_port)) {
        if (busy) {
          shell_log("shell: core start failed: %s (busy port %d)",
                    error.c_str(), busy_port);
        } else {
          shell_log("shell: core start failed: %s", error.c_str());
        }
        // The service may have brought its core up while ours was starting.
        stop_core();
        if (find_running_core(running)) {
          port = running.port;
          token = running.token;
          client_token = running.client_token;
          tls = running.tls;
          shell_log("shell: reusing core port=%d pid=%ld after a start "
                    "failure", port, running.pid);
        } else {
          std::string detail = error;
          if (!output_tail.empty()) {
            detail += "\n\nLast output from molink-core:\n";
            detail += output_tail;
          }
          detail +=
              "\n\nAn existing moLink instance may be running but not "
              "answering. Check the core logs under "
              "~/.local/share/molink/logs, or stop the moLinkSession service "
              "and try again.";
          shell_log("shell: giving up: no reachable core");
          if (g_smoke) {
            // A modal dialog would hang an automated smoke run; report the
            // failure on stdout like the other startup errors.
            std::printf("SHELL_SMOKE_FAIL %s\n", error.c_str());
            std::fflush(stdout);
            return 1;
          }
          show_startup_error("moLink could not start its core", detail);
          return 1;
        }
      } else {
        shell_log("shell: spawned core port=%d pid=%d", port,
                  static_cast<int>(g_core_pid));
      }
    }

    g_core_tls = tls;
    g_active_port = port;
    const std::string host = ui_host();
    url = std::string(g_core_tls ? "https://" : "http://") + url_host(host) +
          ":" + std::to_string(port) + "/?host=";
    url += host + "&port=" + std::to_string(port);
    // The core is publishing to a native surface: open the window that draws
    // it, as a sibling process so the WebView keeps owning the UI.
    if (!surface_path.empty()) {
      const std::string executable = exe_path();
      if (!executable.empty()) {
        char* child_argv[] = {const_cast<char*>(executable.c_str()),
                              const_cast<char*>("--surface"),
                              const_cast<char*>(surface_path.c_str()), nullptr};
        g_spawn_async(nullptr, child_argv, nullptr,
                      static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH), nullptr,
                      nullptr, nullptr, nullptr);
      }
    }
    url += "&shell=1&platform=linux";
    const std::string monospace_font = read_system_monospace_font();
    if (!monospace_font.empty()) {
      gchar* escaped =
          g_uri_escape_string(monospace_font.c_str(), nullptr, FALSE);
      if (escaped != nullptr) {
        url += "&termFont=";
        url += escaped;
        g_free(escaped);
      }
    }
    if (!client_token.empty()) url += "&client=" + client_token;
  }

  GtkWidget* window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
  g_main_window = window;
  gtk_window_set_title(GTK_WINDOW(window), "moLink");
  gtk_window_set_default_size(GTK_WINDOW(window), 1280, 820);
  gtk_window_set_resizable(GTK_WINDOW(window), TRUE);
  gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
  gtk_widget_set_app_paintable(window, TRUE);

  GdkScreen* screen = gtk_widget_get_screen(window);
  GdkVisual* rgba_visual = gdk_screen_get_rgba_visual(screen);
  if (rgba_visual != nullptr && gdk_screen_is_composited(screen)) {
    gtk_widget_set_visual(window, rgba_visual);
  }
  const std::string icon_path = find_icon();
  if (!icon_path.empty()) {
    gtk_window_set_icon_from_file(GTK_WINDOW(window), icon_path.c_str(), nullptr);
  }

  GtkWidget* view = webkit_web_view_new();
  g_web_view = WEBKIT_WEB_VIEW(view);
  WebKitSettings* settings = webkit_web_view_get_settings(WEBKIT_WEB_VIEW(view));
  webkit_settings_set_enable_developer_extras(settings, TRUE);
  webkit_settings_set_enable_fullscreen(settings, TRUE);
  webkit_settings_set_javascript_can_access_clipboard(settings, TRUE);
  webkit_settings_set_javascript_can_open_windows_automatically(settings, TRUE);
  // getUserMedia for voice calls. The permission handler above only allows
  // requests from the core's origin; WebRTC carries the capture pipeline on
  // newer WebKitGTK releases.
  webkit_settings_set_enable_media_stream(settings, TRUE);
  webkit_settings_set_enable_webrtc(settings, TRUE);
  // In the GTK3 (4.1) API the download signal lives on the context, not the
  // view; a view connection is silently invalid and leaves WebKit's default
  // handler in charge.
  g_signal_connect(webkit_web_view_get_context(WEBKIT_WEB_VIEW(view)),
                   "download-started", G_CALLBACK(on_download_started), nullptr);
  gtk_container_add(GTK_CONTAINER(window), view);

  static const std::string origin =
      std::string(g_core_tls ? "https://" : "http://") +
      url_host(ui_host()) + ":";
  g_signal_connect(view, "permission-request",
                   G_CALLBACK(on_permission_request),
                   const_cast<char*>(origin.c_str()));
  g_signal_connect(view, "load-failed-with-tls-errors",
                   G_CALLBACK(on_tls_error), nullptr);
  g_signal_connect(view, "create", G_CALLBACK(on_create_web_view), nullptr);
  g_signal_connect(view, "load-changed", G_CALLBACK(on_load_changed), nullptr);
  g_signal_connect(view, "load-failed", G_CALLBACK(on_load_failed), nullptr);
  g_signal_connect(window, "key-press-event", G_CALLBACK(on_key_press), nullptr);
  g_signal_connect(window, "destroy", G_CALLBACK(on_destroy), nullptr);
  g_signal_connect(window, "delete-event", G_CALLBACK(on_delete_event), nullptr);
  g_signal_connect(window, "size-allocate", G_CALLBACK(on_size_allocate), nullptr);
  g_signal_connect(window, "window-state-event", G_CALLBACK(on_window_state),
                   nullptr);
  // The grab must not survive focus loss, unmapping (hide-to-tray) or a
  // minimized window; each of these is an independent escape hatch.
  g_signal_connect(window, "focus-out-event", G_CALLBACK(on_grab_focus_out),
                   nullptr);
  g_signal_connect(window, "focus-in-event", G_CALLBACK(on_grab_focus_in),
                   nullptr);
  g_signal_connect(window, "unmap", G_CALLBACK(on_grab_unmap), nullptr);
  // Ctrl+Alt+Shift+Escape is checked before WebKit sees the key, so the page
  // never forwards a lone Escape release to the remote.
  gtk_key_snooper_install(on_grab_key_snooper, window);

  WebKitUserContentManager* content_manager =
      webkit_web_view_get_user_content_manager(WEBKIT_WEB_VIEW(view));
  webkit_user_content_manager_register_script_message_handler(content_manager,
                                                              "molink");
  g_signal_connect(content_manager, "script-message-received::molink",
                   G_CALLBACK(on_script_message), window);

  // The page starts this drag by name (`drag-out:`); GTK still needs the
  // window registered as a source so the data-get/drag-end signals fire.
  static GtkTargetEntry drag_targets[] = {
      {const_cast<gchar*>("text/uri-list"), 0, 0},
      {const_cast<gchar*>("text/plain;charset=utf-8"), 0, 1},
      {const_cast<gchar*>("x-special/gnome-copied-files"), 0, 2},
  };
  gtk_drag_source_set(window, GDK_BUTTON1_MASK, drag_targets,
                      G_N_ELEMENTS(drag_targets), GDK_ACTION_COPY);
  g_signal_connect(window, "drag-data-get", G_CALLBACK(on_drag_data_get),
                   nullptr);
  g_signal_connect(window, "drag-failed", G_CALLBACK(on_drag_failed), nullptr);
  g_signal_connect(window, "drag-end", G_CALLBACK(on_drag_end), nullptr);
  prune_stale_drag_out();

  if (!g_url_mode) setup_tray(window);

  GtkCssProvider* css = gtk_css_provider_new();
  gtk_css_provider_load_from_data(
      css,
      "window, .background { background-color: transparent; }"
      "webkitwebview { background-color: #0f1719; }",
      -1, nullptr);
  gtk_style_context_add_provider_for_screen(
      gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

  webkit_web_view_load_uri(WEBKIT_WEB_VIEW(view), url.c_str());
  if (g_start_hidden && !g_url_mode) {
    // Login launch: realize the window long enough to start the WebView, then
    // unmap it before the main loop paints the first frame. The core and tray
    // stay alive; the tray/hotkey restore shows the already-loaded page.
    gtk_widget_show_all(window);
    gtk_widget_hide(window);
    if (g_tray_icon != nullptr) {
      gtk_status_icon_set_visible(g_tray_icon, TRUE);
    }
    maybe_show_tray_balloon();
    log_tray("hide");
  } else {
    gtk_widget_show_all(window);
    apply_window_shape(window);
  }
  // Safety net for the paths that never deliver another size-allocate to the
  // WebView (notably a window the WM restores maximized at startup). The
  // check is a cheap no-op when the allocation already matches.
  g_timeout_add(500,
                [](gpointer data) -> gboolean {
                  GtkWidget* window = GTK_WIDGET(data);
                  // The rounded-corner shape region is sized when it is
                  // applied. A window the WM maximizes at startup can keep the
                  // region from its default size, clipping the maximized
                  // window even though the WebView itself is correct. The GDK
                  // state is authoritative here, unlike the event flags.
                  GdkWindow* gdk_window = gtk_widget_get_window(window);
                  if (gdk_window != nullptr) {
                    const GdkWindowState state =
                        gdk_window_get_state(gdk_window);
                    if ((state & GDK_WINDOW_STATE_MAXIMIZED) != 0 ||
                        (state & GDK_WINDOW_STATE_FULLSCREEN) != 0) {
                      apply_square_shape(window);
                    }
                  }
                  force_child_allocate(window);
                  return G_SOURCE_CONTINUE;
                },
                window);
  g_timeout_add_seconds(10, log_viewport, view);

  if (!g_url_mode) g_timeout_add_seconds(1, check_core, nullptr);
  if (g_smoke) g_timeout_add_seconds(15, smoke_timeout, nullptr);
  g_unix_signal_add(SIGTERM, on_quit_signal, nullptr);
  g_unix_signal_add(SIGINT, on_quit_signal, nullptr);

  gtk_main();
  stop_core();
  return g_exit_code;
}
