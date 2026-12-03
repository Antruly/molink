#include <atomic>
#include <chrono>
#include <clocale>
#include <exception>
#include <filesystem>
#include <fstream>
#include <csignal>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <thread>

#include <net/uvcpp_tcp_client.h>
#include <handle/uvcpp_timer.h>
#include <uvcpp/uvcpp_config.h>
#include <webapp/uvcpp_web_app.h>
#include <webapp/uvcpp_web_json.h>
#include <webapp/uvcpp_web_ws.h>

#include "api.h"
#include "audio/audio.h"
#include "audio/voice.h"
#include "auth_state.h"
#include "call_hub.h"
#include "port_forward.h"
#include "capture/capture.h"
#include "capture/capture_switch.h"
#include "capture/windows_secure_capture.h"
#include "chat_hub.h"
#include "clipboard/clipboard.h"
#include "clipboard_lazy.h"
#include "config.h"
#include "crash_dump.h"
#include "shutdown_flag.h"
#include "surface/frame_surface.h"
#include "diag_log.h"
#include "display/session_type.h"
#include "discovery.h"
#include "identity.h"
#include "tls_identity.h"
#include "lock_state.h"
#include "network_settings.h"
#include "input/input.h"
#if defined(_WIN32)
#include "input/windows_secure_input.h"
#endif
#include "server_client.h"
#include "p2p/p2p_manager.h"
#include "transport/connect_proxy.h"
#include "transport/direct_proxy.h"
#include "transport/h3_ws_listener.h"
#include "transport/quic_listener.h"
#include "transport/tcp_listener.h"
#include "ui_store.h"
#include "session_registry.h"
#include "util.h"
#include "version.h"
#include "service_control.h"
#include "session_controller.h"
#include "terminal/terminal_service.h"
#include "terminal/terminal_ws.h"
#include "transport/web_ws_transport.h"
#include "transport/ws_transport.h"

#ifdef _WIN32
#include <process.h>
#include <shellapi.h>
#include <windows.h>
#define MOLINK_GETPID _getpid
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#define MOLINK_GETPID getpid
#endif

namespace {

volatile std::sig_atomic_t g_stop = 0;

/// Why this process is leaving. The first cause wins: a SIGTERM delivered
/// while the parent watcher is already shutting the core down must not hide
/// the real reason.
enum class exit_reason : int {
  none = 0,
  normal,
  signal,
  parent_gone,
  listen_failed,
  exception,
};

std::atomic<int> g_exit_reason{static_cast<int>(exit_reason::none)};
std::atomic<int> g_exit_signal{0};
/// Set once app.exit has been written, so a terminate/abort pair does not log
/// the same exit twice.
std::atomic<bool> g_exit_logged{false};

void note_exit_reason(exit_reason reason) {
  int expected = static_cast<int>(exit_reason::none);
  g_exit_reason.compare_exchange_strong(expected, static_cast<int>(reason));
}

void log_app_exit(const char* reason, int code, int signal_number = 0) {
  // An abrupt crash can race the normal exit path; one line is enough.
  if (g_exit_logged.exchange(true)) return;
  try {
    std::vector<molink::diag_field> fields;
    fields.push_back({"reason", reason});
    fields.push_back({"code", std::to_string(code)});
    if (signal_number > 0) {
      fields.push_back({"signal", std::to_string(signal_number)});
    }
    molink::diag().log(molink::diag_level::info, "app.exit", std::string(),
                       fields);
  } catch (...) {
    // Logging must never turn a normal exit into a crash.
  }
}

void on_signal(int signal_number) {
  g_stop = 1;
  g_exit_signal.store(signal_number);
  note_exit_reason(exit_reason::signal);
}

/// Today's diagnostic file. The crash handler receives it at startup and again
/// once a day, so its app.crash line lands on the current day's timeline.
std::string current_diag_file() {
  const auto epoch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
  return molink::default_diag_directory() + "/" +
         molink::diag_log::file_name_for_day(epoch_ms);
}

#if defined(_WIN32)
BOOL WINAPI on_console_ctrl(DWORD type) {
  const char* reason = "console";
  int code = static_cast<int>(type);
  switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
      note_exit_reason(exit_reason::signal);
      g_exit_signal.store(0);
      g_stop = 1;
      return TRUE;
    case CTRL_CLOSE_EVENT:
      reason = "console-close";
      break;
    case CTRL_LOGOFF_EVENT:
      reason = "console-logoff";
      break;
    case CTRL_SHUTDOWN_EVENT:
      reason = "console-shutdown";
      break;
    default:
      break;
  }
  note_exit_reason(exit_reason::signal);
  log_app_exit(reason, code);
  // Returning FALSE lets the default handler terminate the process after the
  // line above has reached the diagnostic file.
  return FALSE;
}

#endif

bool process_alive(long pid) {
#ifdef _WIN32
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                         static_cast<DWORD>(pid));
  if (h == nullptr) return false;
  DWORD code = 0;
  const bool ok = GetExitCodeProcess(h, &code) != 0 && code == STILL_ACTIVE;
  CloseHandle(h);
  return ok;
#else
  if (pid <= 0) return false;
  // Signal 0 performs the permission and existence checks without delivering
  // anything. EPERM still means the process exists.
  return ::kill(static_cast<pid_t>(pid), 0) == 0 || errno == EPERM;
#endif
}

/// Find the built frontend. Explicit configuration wins, then the environment,
/// then the layouts used by the development tree and installed bundles.
std::string resolve_web_root(const molink::core_config& cfg) {
  namespace fs = std::filesystem;
  if (!cfg.web_root.empty()) return cfg.web_root;
  if (const char* env = std::getenv("MOLINK_WEB_ROOT")) return env;

  std::vector<fs::path> candidates;
  candidates.push_back("frontend/dist");
  candidates.push_back("../frontend/dist");
  std::error_code ec;
#if defined(_WIN32)
  wchar_t module_path[32768] = {};
  const DWORD length =
      GetModuleFileNameW(nullptr, module_path,
                         static_cast<DWORD>(std::size(module_path)));
  const fs::path exe =
      length > 0 ? fs::path(module_path) : fs::path();
#else
  const fs::path exe = fs::read_symlink("/proc/self/exe", ec);
#endif
  if (!exe.empty()) {
    const fs::path dir = exe.parent_path();
    candidates.push_back(dir / "web");
    // The packaged layout keeps bin/ and web/ side by side
    // (/opt/molink/bin, /opt/molink/web).
    candidates.push_back(dir / "../web");
    candidates.push_back(dir / "../share/molink/web");
    candidates.push_back(dir / "../../frontend/dist");
  }
  for (const fs::path& candidate : candidates) {
    if (fs::exists(candidate / "index.html", ec)) {
      return candidate.lexically_normal().string();
    }
  }
  return std::string();
}

/// Opens the local web UI in the user's default browser (`--open-ui`).
void open_in_browser(const std::string& url) {
  std::cerr << "molink: opening the web UI at " << url << "\n";
#if defined(_WIN32)
  // ShellExecuteA on a local http URL is the default-browser launch; it does
  // not block the core.
  ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
  const std::string command = "open '" + url + "' >/dev/null 2>&1 &";
  std::system(command.c_str());
#else
  const std::string command = "xdg-open '" + url + "' >/dev/null 2>&1 &";
  std::system(command.c_str());
#endif
}

void print_usage() {
  std::cout
      << "molink-core " MOLINK_VERSION "\n\n"
      << "Usage: molink-core [options]\n\n"
      << "  --host <addr>        bind address (default 0.0.0.0; use 127.0.0.1/::1\n"
      << "                       for local-only access)\n"
      << "  --port <n>           web/API/WS port (default 28418; 0 = ephemeral)\n"
      << "  --http3-port <n>     HTTP/3 QUIC web port (default 28419; reserved)\n"
      << "  --quic-port <n>      direct QUIC data port (default 28420; reserved)\n"
      << "  --tcp-data-port <n>  direct TCP data port (default 28421; reserved)\n"
      << "  --udp-port <n>       direct UDP data port (default 28422; reserved)\n"
      << "  --token <secret>     shared token; generated if omitted\n"
      << "  --allow-remote       permit an explicitly chosen non-loopback\n"
      << "                       --host\n"
      << "  --parent-pid <pid>   exit when that process disappears\n"
      << "  --capture-fps <n>    screen capture frames per second (default 15)\n"
      << "  --tile-size <n>      tile edge in pixels (0 = auto; default 0)\n"
      << "  --change-threshold <n>  per-channel delta treated as unchanged\n"
      << "                        (default 4; 0 = exact comparison)\n"
      << "  --no-capture         use synthetic test frames instead of the screen\n"
      << "  --no-input           disable pointer and keyboard injection\n"
      << "  --no-compress        send raw BGRA tiles instead of zlib-compressed\n"
      << "  --no-clipboard       disable clipboard synchronization\n"
      << "  --web-root <dir>     serve a built frontend at / (default: auto)\n"
      << "  --print-ready        print one JSON line on stdout when ready\n"
      << "  --open-ui            open the local web UI in the default browser\n"
      << "                       (the URL carries the per-run client token)\n"
      << "  --update             check for a newer release; install it when the\n"
      << "                       current installation form is supported\n"
      << "  --check-only         with --update: print the result and exit\n"
      << "                       (0 = update available, 2 = already current)\n"
      << "  --asset <name>       override the selected release artifact\n"
      << "  --restart            relaunch moLink after a successful install\n"
      << "  --version            print version and exit\n"
      << "  --help               show this help\n";
}

void print_ready(const molink::core_config& cfg, int port,
                 const std::string& token, const std::string& client_token,
                 const std::string& capture_backend,
                 const std::string& input_backend,
                 const std::string& device_id, bool http2_available,
                 bool quic_available, bool tcp_available,
                 bool http3_available, int tile_size, int change_threshold,
                 bool tls_enabled, const std::string& cert_fingerprint) {
  uvcpp::uvcpp_json j;
  j["event"] = "ready";
  j["service"] = MOLINK_CORE_SERVICE;
  j["version"] = MOLINK_VERSION;
  j["protocol"] = 1;
  j["pid"] = static_cast<long long>(MOLINK_GETPID());
  j["host"] = cfg.host;
  j["port"] = port;
  j["token"] = token;
  j["client_token"] = client_token;
  j["session_endpoint"] = "/ws/session";
  j["transport"] = "websocket";
  j["tls"] = tls_enabled;
  if (!cert_fingerprint.empty()) j["tls_fingerprint"] = cert_fingerprint;
  j["session_scheme"] = tls_enabled ? "wss" : "ws";
  j["transports"] = uvcpp::uvcpp_json::array();
  j["transports"].push_back("websocket");
  if (quic_available) j["transports"].push_back("quic");
  if (tcp_available) j["transports"].push_back("tcp");
  if (http3_available) j["transports"].push_back("http3");
  if (http2_available) j["transports"].push_back("http2");
  j["ports"]["web"] = port;
  j["ports"]["http3"] = cfg.http3_port;
  j["ports"]["quic"] = cfg.quic_port;
  j["ports"]["tcp_data"] = cfg.tcp_data_port;
  j["ports"]["udp_data"] = cfg.udp_port;
  j["device_id"] = device_id;
  j["capture"] = capture_backend;
  j["tile_size"] = tile_size;
  j["change_threshold"] = change_threshold;
  j["input"] = input_backend;
  j["synthetic_frames"] = capture_backend == "synthetic";
  // The native picture surface, when MOLINK_SURFACE enabled it: the shell
  // opens a window on this path and draws the picture without the WebView.
  {
    const std::string surface_path = molink::frame_surface::instance().path();
    if (!surface_path.empty()) j["surface"] = surface_path;
  }
  // What the native shell can advertise in its hello: the core owns the
  // decoders and publishes them on the shared surface, so a viewer built
  // without libvpx/dav1d must not claim VP9/VP8/AV1 to the host (that is how a
  // Win7 client showed a blank picture while input worked).
  j["video_decoders"] = uvcpp::uvcpp_json::array();
#if defined(MOLINK_HAVE_VPX) && MOLINK_HAVE_VPX
  j["video_decoders"].push_back("vp9");
  j["video_decoders"].push_back("vp8");
#endif
#if defined(MOLINK_HAVE_DAV1D) && MOLINK_HAVE_DAV1D
  j["video_decoders"].push_back("av1");
#endif
  // The loopback web UI gate needs this token; a browser opened by hand has
  // no way to know it, which is why a packaged `start-browser-ui.cmd` that
  // opened a bare URL showed a 403 instead of the app.
  j["ui_url"] = std::string(tls_enabled ? "https://" : "http://") +
                "127.0.0.1:" + std::to_string(port) + "/?client=" +
                client_token;
  std::cout << uvcpp::uvcpp_json_dump(j) << std::endl;
}

#if defined(_WIN32)
// The anonymous namespace is outside `molink`, so bring the injector type in
// by name before deriving the adapter (Linux does not compile this block).
using molink::input_injector;

/// Routes input to the injector that can reach the desktop currently shown.
///
/// SendInput only works on the normal input desktop and is blocked by UIPI
/// for elevated windows. The helper pipe (SYSTEM) reaches the lock/UAC
/// desktop and elevated windows. The capture backend tells us which desktop
/// is on screen, and either backend can stand in when the other fails.
class adaptive_input final : public input_injector {
 public:
  adaptive_input(std::unique_ptr<input_injector> direct,
                 std::unique_ptr<input_injector> secure,
                 std::function<bool()> secure_desktop)
      : direct_(std::move(direct)),
        secure_(std::move(secure)),
        secure_desktop_(std::move(secure_desktop)) {}

  bool available() const override {
    return (direct_ != nullptr && direct_->available()) ||
           (secure_ != nullptr && secure_->available());
  }
  std::string backend() const override {
    const input_injector* chosen = preferred();
    return chosen != nullptr ? chosen->backend() : std::string("none");
  }
  void set_display_rect(int x, int y, int width, int height) override {
    if (direct_) direct_->set_display_rect(x, y, width, height);
    if (secure_) secure_->set_display_rect(x, y, width, height);
  }
  status move(double x, double y) override {
    return dispatch([x, y](input_injector& i) { return i.move(x, y); });
  }
  status button(int button, bool down) override {
    return dispatch(
        [button, down](input_injector& i) { return i.button(button, down); });
  }
  status wheel(int dx, int dy) override {
    return dispatch([dx, dy](input_injector& i) { return i.wheel(dx, dy); });
  }
  status key(const std::string& code, bool down) override {
    return dispatch(
        [&code, down](input_injector& i) { return i.key(code, down); });
  }
  status text(const std::string& utf8) override {
    return dispatch([&utf8](input_injector& i) { return i.text(utf8); });
  }
  void release_all() override {
    if (direct_) direct_->release_all();
    if (secure_) secure_->release_all();
  }

 private:
  bool prefer_secure() const {
    return secure_ != nullptr && secure_desktop_ && secure_desktop_();
  }
  input_injector* preferred() const {
    if (prefer_secure()) return secure_.get();
    return direct_ != nullptr ? direct_.get() : secure_.get();
  }
  input_injector* fallback() const {
    if (preferred() == direct_.get()) return secure_.get();
    return direct_.get();
  }
  template <typename Fn>
  status dispatch(Fn fn) {
    input_injector* first = preferred();
    if (first == nullptr) return status::unavailable;
    const status result = fn(*first);
    if (result == status::unavailable) {
      input_injector* second = fallback();
      if (second != nullptr && second != first) {
        const status retry = fn(*second);
        if (retry != status::unavailable) return retry;
      }
    }
    return result;
  }

  std::unique_ptr<input_injector> direct_;
  std::unique_ptr<input_injector> secure_;
  std::function<bool()> secure_desktop_;
};
#endif

int update_exit_code(molink::update_result result) {
  switch (result) {
    case molink::update_result::ok:
      return 0;
    case molink::update_result::up_to_date:
      return 2;
    case molink::update_result::checksum:
      return 3;
    case molink::update_result::privilege:
      return 4;
    case molink::update_result::network:
      return 5;
    case molink::update_result::failed:
      break;
  }
  return 1;
}

uvcpp::uvcpp_json update_asset_json(const molink::update::asset& asset) {
  uvcpp::uvcpp_json item;
  item["name"] = asset.name;
  item["url"] = asset.url;
  item["size"] = static_cast<long long>(asset.size);
  item["sha256"] = asset.digest;
  return item;
}

/// Headless `--update`. Never starts the web server, so it can be run from a
/// script or a scheduler while moLink is closed. Exit codes are part of the
/// interface: 0 success, 2 current, 3 checksum, 4 privilege, 5 network.
int run_update_cli(const molink::core_config& cfg) {
  molink::update_settings settings;
  settings.current_version = MOLINK_VERSION;
  std::string core_path;
  settings.env = molink::update_service::detect_environment(cfg.parent_pid,
                                                            &core_path);
  settings.core_path = core_path;
  const char* appimage = std::getenv("APPIMAGE");
  if (appimage != nullptr) settings.appimage_path = appimage;
  settings.parent_pid = cfg.parent_pid;
  // An explicit artifact name is the caller's decision; the install step
  // still refuses a form it cannot handle.
  settings.require_form_asset = cfg.update_asset.empty();
  // The CLI returns after the new build has been launched; the process is
  // about to exit on its own, so there is nothing extra to stop.
  settings.request_exit = [] {};

  auto service = std::make_shared<molink::update_service>(std::move(settings));
  const molink::update_result checked = service->check_blocking();
  const molink::update_snapshot state = service->snapshot();
  if (checked == molink::update_result::network ||
      checked == molink::update_result::failed) {
    std::cerr << "molink update: "
              << (state.message.empty() ? "update check failed"
                                        : state.message)
              << "\n";
    return update_exit_code(checked == molink::update_result::network
                                ? checked
                                : molink::update_result::failed);
  }

  int asset_index = state.asset_index;
  if (!cfg.update_asset.empty()) {
    asset_index = service->asset_index_by_name(cfg.update_asset);
    if (asset_index < 0) {
      std::cerr << "molink update: no release asset named "
                << cfg.update_asset << "\n";
      return 1;
    }
  }
  const std::vector<molink::update::asset> assets =
      service->available_assets();
  const molink::update::asset selected =
      asset_index >= 0 && asset_index < static_cast<int>(assets.size())
          ? assets[static_cast<std::size_t>(asset_index)]
          : molink::update::asset{};

  if (cfg.update_check_only) {
    uvcpp::uvcpp_json j;
    j["current"] = state.current;
    j["latest"] = state.latest;
    j["update_available"] = state.update_available;
    j["form"] = state.form;
    if (!selected.name.empty()) {
      j["asset"] = update_asset_json(selected);
    } else {
      j["asset"] = nullptr;
    }
    std::cout << uvcpp::uvcpp_json_dump(j) << "\n";
    return state.update_available ? 0 : 2;
  }

  if (!state.update_available) {
    std::cerr << "molink update: already up to date (v" << state.current
              << ")\n";
    return 2;
  }
  std::cerr << "molink update: installing v" << state.latest << " ("
            << selected.name << ")\n";
  const molink::update_result applied =
      service->apply_blocking(asset_index, cfg.update_restart);
  const molink::update_snapshot done = service->snapshot();
  if (applied == molink::update_result::ok) {
    std::cerr << "molink update: " << done.message << "\n";
  } else if (!done.message.empty()) {
    std::cerr << "molink update: " << done.message << "\n";
  }
  return update_exit_code(applied);
}

}  // namespace

int main(int argc, char** argv) {
#if defined(__linux__)
  // Let the health watchdog attach gdb and dump thread stacks before it
  // restarts us. Yama's ptrace_scope=1 blocks a sibling process otherwise.
  prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#endif
#if defined(_WIN32)
  // The manifest already selects UTF-8 as the ANSI code page on Windows 10+;
  // this also covers the C runtime's narrow functions where the OS honours it.
  // Failure is harmless (older Windows keeps its code page).
  std::setlocale(LC_ALL, ".UTF-8");
  // The console itself stays on the OEM code page (936 on a Chinese Windows),
  // which turns every UTF-8 line into mojibake -- including the verification
  // code in the startup summary, the one line needed to connect. Switch both
  // directions to UTF-8; a failure only leaves the previous code page.
  SetConsoleOutputCP(CP_UTF8);
  SetConsoleCP(CP_UTF8);
#endif
  molink::init_frame_surface_from_env();
  using namespace molink;

#if defined(_WIN32)
  // Keep GetSystemMetrics/BitBlt/SendInput in physical pixels. System DPI
  // awareness (SetProcessDPIAware) is virtualized on a per-monitor scaling
  // different from the system DPI: a 1920x1080 screen at 112.5% then reports
  // and captures 1707x960 logical pixels. Prefer per-monitor v2, fall back to
  // per-monitor, then to the Windows 7 system-DPI API.
  using set_dpi_ctx_fn = BOOL(WINAPI*)(void*);
  using set_dpi_awareness_fn = HRESULT(WINAPI*)(int);
  bool dpi_ok = false;
  if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    auto set_ctx = reinterpret_cast<set_dpi_ctx_fn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx != nullptr) {
      // PER_MONITOR_AWARE_V2 = -4
      dpi_ok = set_ctx(reinterpret_cast<void*>(-4)) != FALSE;
    }
  }
  if (!dpi_ok) {
    // shcore.dll is not loaded into every process; load it explicitly so the
    // per-monitor fallback also works on Windows 8.1.
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
      auto set_awareness = reinterpret_cast<set_dpi_awareness_fn>(
          GetProcAddress(shcore, "SetProcessDpiAwareness"));
      if (set_awareness != nullptr) {
        // PROCESS_PER_MONITOR_DPI_AWARE = 2
        dpi_ok = SUCCEEDED(set_awareness(2));
      }
    }
  }
  if (!dpi_ok) SetProcessDPIAware();
#endif

  core_config cfg;
  std::string err;
  if (!parse_args(argc, argv, cfg, err)) {
    std::cerr << "molink-core: " << err << "\n";
    return 2;
  }
  if (cfg.show_help) {
    print_usage();
    return 0;
  }
  if (cfg.show_version) {
    std::cout << "molink-core " MOLINK_VERSION " (protocol 1)\n";
    return 0;
  }
  if (cfg.update) {
    return run_update_cli(cfg);
  }

  std::string identity_error;
  const device_identity identity = load_identity(cfg, identity_error);
  cfg.token = identity.token;
  if (!identity_error.empty()) {
    std::fprintf(stderr, "molink identity: %s\n", identity_error.c_str());
  }

  // Security settings own the long-term code and the bind policy. Existing
  // installations migrate the old token file into the long-term slot.
  app_settings stored_settings = load_settings();
  if (stored_settings.long_term_code.empty()) {
    stored_settings.long_term_code = identity.token;
  }
  // Local diagnostics are on by default and survive restarts. Cleanup runs
  // once here and again on the first write of each day; a disabled logger
  // neither creates the directory nor deletes existing files.
  diag().set_enabled(stored_settings.diag_logs_enabled);
  if (stored_settings.diag_logs_enabled) {
    diag().cleanup_old_files();
    std::vector<diag_field> fields;
    fields.push_back({"version", MOLINK_VERSION});
    fields.push_back({"platform", device_platform()});
    fields.push_back({"device", identity.device_id});
    diag().log(diag_level::info, "app.start", std::string(), fields);
  }
  // How this process reaches the desktop. Linux capture and input only have
  // an X11 backend, so inside a Wayland session they talk to XWayland and
  // native Wayland clients are invisible. Say so instead of degrading
  // silently; the UI reads the same value from /api/state.
  molink::display::session_type session_type =
      molink::display::session_type::unknown;
#if defined(__linux__)
  {
    const auto env_value = [](const char* name) {
      const char* value = std::getenv(name);
      return value != nullptr ? std::string(value) : std::string();
    };
    session_type = molink::display::detect_session_type(
        env_value("XDG_SESSION_TYPE"), env_value("WAYLAND_DISPLAY"),
        env_value("DISPLAY"));
    const bool wayland_session =
        session_type == molink::display::session_type::wayland;
    const char* backend =
        wayland_session ? "portal"
                        : (session_type == molink::display::session_type::x11
                               ? "x11"
                               : "unknown");
    diag().log(diag_level::info, "display.session", std::string(),
               {{"type", molink::display::session_type_name(session_type)},
                {"capture", backend},
                {"input", backend}});
    if (wayland_session) {
      const std::string message =
          "Wayland session: capture and input use xdg-desktop-portal. The "
          "first start asks for screen sharing and remote control; if the "
          "dialog is denied, moLink falls back to XWayland applications.";
      diag().log(diag_level::info, "display.wayland", message);
      std::fprintf(stderr, "molink display: %s\n", message.c_str());
    }
  }
#endif
#if defined(_WIN32)
  // Console logoff/shutdown still leaves one app.exit line before the process
  // disappears.
  SetConsoleCtrlHandler(on_console_ctrl, TRUE);
#endif
  // Fatal signals (POSIX) and unhandled exceptions (Windows) write an
  // in-process crash report. The systemd coredump for our own builds is
  // frequently unreadable (coredumpctl permission), so a SIGSEGV seen only as
  // "uv_run in connect_wait" would otherwise leave no usable evidence.
  install_crash_handlers(config_directory(),
                         diag().enabled() ? current_diag_file()
                                          : std::string());
  std::set_terminate([] {
    note_exit_reason(exit_reason::exception);
    log_app_exit("exception", 134);
    std::_Exit(134);
  });
  // The first write of a new day also prunes, but a host that stays idle
  // overnight should still drop the eighth-oldest file at the day boundary.
  // The check inside cleanup_old_files() respects the recording switch.
  std::thread([] {
    while (!g_stop) {
      std::this_thread::sleep_for(std::chrono::minutes(30));
      if (g_stop) break;
      diag().cleanup_old_files();
      // A long-running host crosses midnight; keep the crash handler's
      // app.crash line on the current day's file.
      set_crash_diag_file(diag().enabled() ? current_diag_file()
                                           : std::string());
    }
  }).detach();
  auto auth = std::make_shared<auth_state>(std::move(stored_settings));
  // Controller-side port mappings (local listeners tunnelled through the
  // outbound session). They share the settings file with the ordinary
  // settings via `port_mapping=` lines. Listening itself is not a host
  // capability: the *target* still refuses every forward-open while its own
  // `port_forward_enabled` is off (handled in session_controller). This is
  // why the enabled callback is always true on the viewer side.
  std::string portmap_settings_path;
  if (!config_directory().empty()) {
    portmap_settings_path =
        (std::filesystem::path(config_directory()) / "settings").string();
  }
  auto port_forward_manager_state = std::make_shared<port_forward_manager>(
      make_settings_port_forward_store(portmap_settings_path),
      [] { return true; });
  // Self-signed per-device certificate. It is generated once and reused so a
  // client's fingerprint pin survives restarts. TLS is opt-in (LAN default
  // off); the relay path keeps using the directory's WSS.
  const tls_identity tls = load_or_create_tls_identity(config_directory(),
                                                       identity.device_id);
  if (!tls.ok()) {
    std::fprintf(stderr, "molink tls: %s\n", tls.error.c_str());
  }
  bool tls_enabled = auth->settings().encrypt_lan && tls.ok();
#if !UVCPP_OPENSSL_ENABLE
  // The core may have its own OpenSSL (it generates the device certificate),
  // but HTTPS is served by libuvcpp. A libuvcpp built without TLS has no
  // enable_ssl at all, so the settings must report encryption as unavailable
  // instead of failing to compile or silently serving plain HTTP. Decide this
  // before the routes are registered: /api/device advertises the scheme.
  if (tls_enabled) {
    std::fprintf(stderr,
                 "molink tls: libuvcpp was built without TLS; encryption is "
                 "unavailable\n");
    tls_enabled = false;
  }
#endif
  // Only the shell receives this token (through the ready line). It gates the
  // loopback web UI when allow_web_client is off.
  const std::string client_token = generate_token();
  // Persist it next to the device token. The GUI gets it from the ready line,
  // but when the GUI cannot start or the page is stuck behind the access code
  // there is no other way to open the local UI or to drive the loopback API
  // from a script. A local file readable only by this user is the smallest
  // fix; it never leaves the machine.
  if (!config_directory().empty()) {
    const std::filesystem::path path =
        std::filesystem::path(config_directory()) / "client_token";
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) {
      out << client_token << "\n";
      out.close();
    }
  }
  // The listener stays on 0.0.0.0 so the Security toggle can take effect
  // immediately; `allow_remote_access` is enforced by the connection hook
  // below. An explicit --host 127.0.0.1 still binds local-only.

  auto registry = std::make_shared<session_registry>();
  auto access_requests = std::make_shared<access_request_registry>();
  auto chat = std::make_shared<chat_hub>();
  std::string audio_error;
  std::unique_ptr<audio_source> audio_source = make_audio_source(audio_error);
  std::shared_ptr<audio_hub> audio;
  if (audio_source) {
    audio_hub_options audio_options;
    audio_options.quality = auth->settings().audio_quality;
    // One line per gate state change, not per packet: the default log stays a
    // summary timeline. The viewer count is in audio.stats.
    audio_options.gate_log = [](const char* state, uint64_t silent_ms) {
      diag().log(diag_level::info, "audio.gate", std::string(),
                 {{"state", state},
                  {"silent_ms", std::to_string(silent_ms)}});
    };
    audio =
        std::make_shared<audio_hub>(std::move(audio_source), audio_options);
    const audio_format format = audio->format();
    std::fprintf(stderr,
                 "molink: audio loopback %d Hz, %d channel(s), quality %s\n",
                 format.sample_rate, format.channels,
                 audio->quality().c_str());
  }
  auto call = std::make_shared<call_hub>();
  std::string voice_error;
  std::shared_ptr<voice_engine> voice(make_voice_engine(voice_error));
  if (voice) call->set_host_microphone(voice->microphone_available());
  const uint64_t started_ms = now_ms();

  capture_options capture_opts;
  capture_opts.fps = cfg.capture_fps;
  capture_opts.tile_size =
      cfg.tile_size > 0 ? static_cast<uint16_t>(cfg.tile_size)
                        : choose_tile_size();
  capture_opts.change_threshold = cfg.change_threshold;
  capture_opts.compress = !cfg.no_compress;
  capture_opts.show_remote_cursor = auth->settings().show_remote_cursor;
#if defined(_WIN32)
  // Start the optional session service first: it launches the secure-desktop
  // helper, which start_capture() may prefer over DXGI. On Linux the service
  // is a systemd login autostart for the desktop shell; the core must not
  // start it from inside the app or it would spawn a second instance.
  std::string service_error;
  if (auth->settings().service_desired_running) {
    start_session_service(service_error);
  } else {
    stop_session_service(service_error);
  }
#endif
  std::string capture_note;
  std::shared_ptr<capture_source> capture =
      start_capture(capture_opts, !cfg.no_capture, capture_note);
  if (!capture) {
    std::cerr << "molink-core: " << capture_note << "\n";
    return 1;
  }
#if defined(_WIN32)
  // The input desktop can change in the middle of a session: a lock or a UAC
  // prompt swaps it to one DXGI cannot capture. Watch it and rebuild the
  // capture source for whichever desktop is in front, so the picture keeps
  // working where input already does (the injector falls back to the helper).
  if (!cfg.no_capture) {
    const bool secure_now = capture->is_secure_desktop();
    auto factory = [capture_opts](bool) {
      std::string note;
      return start_capture(capture_opts, true, note);
    };
    auto switcher = std::make_shared<capture_switch>(
        std::move(capture), factory, secure_now);
    capture = switcher;
    std::thread([switcher] {
      bool secure = switcher->secure_desktop();
      // The lock screen and the logon UI transition through states where the
      // helper briefly reports the other desktop. Switching on a single sample
      // swapped to a source that cannot see the secure desktop (black tiles),
      // so a change has to hold for three samples before it is followed.
      bool candidate = secure;
      int candidate_seen = 0;
      while (true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        // A normal user process cannot reliably open the Winlogon desktop, so
        // the SYSTEM helper answers instead; fall back to the local probe when
        // the helper is not running.
        bool reachable = false;
        const bool helper_secure = helper_secure_desktop(reachable);
        const bool now = reachable ? helper_secure : secure_desktop_showing();
        if (now == secure) {
          // Keep the forced-stream window alive for as long as the desktop is
          // secure: a one-shot request expired mid-login and the picture fell
          // back to tiles.
          if (secure) switcher->request_stream(2500);
          candidate = secure;
          candidate_seen = 0;
          continue;
        }
        if (now != candidate) {
          candidate = now;
          candidate_seen = 1;
          continue;
        }
        // Asymmetric: enter the secure desktop quickly (a lock should show up
        // at once) but leave it slowly. Dismissing the lock screen hands the
        // input desktop a Default for a moment while the logon UI starts; a
        // short window swapped sources there and the picture fell back to
        // tiles on the invisible desktop.
        const int needed = now ? 1 : 6;
        if (++candidate_seen < needed) continue;
        candidate_seen = 0;
        if (!switcher->switch_desktop(now)) continue;
        secure = now;
        // The secure desktop (and the few seconds after leaving it) always
        // means the stream: its helper capture cannot keep up with tiles, and
        // the movement rule would keep a static screen on them while the
        // logon desktop is dismissed.
        switcher->request_stream(now ? 10000 : 5000);
        if (std::getenv("MOLINK_STREAM_LOG") != nullptr) {
          std::fprintf(stderr, "host: desktop switched (secure=%d)\n",
                       now ? 1 : 0);
        }
      }
    }).detach();
  }
#endif
  {
    const app_settings prefs = auth->settings();
    av1_encoding_settings av1;
    av1.device = prefs.av1_device;
    av1.speed = prefs.av1_speed;
    av1.qp = prefs.av1_qp;
    av1.max_area_percent = prefs.av1_max_area_percent;
    av1.threads = prefs.av1_threads;
    av1.full_frame = prefs.av1_full_frame;
    capture->set_av1_settings(av1);
    capture->set_keyframe_interval_ms(
        prefs.keyframe_interval_seconds > 0
            ? prefs.keyframe_interval_seconds * 1000
            : 120000);
  }

  if (!cfg.port_explicit) {
    const int saved = load_port_setting("tcp_port", -1);
    if (saved > 0) cfg.port = saved;
  }
  if (!cfg.http3_port_explicit) {
    const int saved = load_port_setting("http3_port", -1);
    if (saved > 0) cfg.http3_port = saved;
  }
  if (!cfg.quic_port_explicit) {
    const int saved = load_port_setting("quic_port", -1);
    if (saved > 0) cfg.quic_port = saved;
  }
  if (!cfg.tcp_data_port_explicit) {
    const int saved = load_port_setting("tcp_data_port", -1);
    if (saved > 0) cfg.tcp_data_port = saved;
  }
  if (!cfg.udp_port_explicit) {
    const int saved = load_port_setting("udp_port", -1);
    if (saved > 0) cfg.udp_port = saved;
  }
  auto network = std::make_shared<network_settings>();
  network->tcp_port.store(cfg.port);
  network->http3_port.store(cfg.http3_port);
  network->quic_port.store(cfg.quic_port);
  network->tcp_data_port.store(cfg.tcp_data_port);
  network->udp_port.store(cfg.udp_port);

  int lock_timeout = cfg.lock_timeout_seconds;
  if (!cfg.lock_timeout_explicit) {
    const int saved = load_lock_timeout_setting(-1);
    if (saved >= 0) lock_timeout = saved;
  }
  auto lock = std::make_shared<lock_state>(lock_timeout);

  session_options session_opts;
  session_opts.auth = auth;
  session_opts.access_requests = access_requests;
  session_opts.version = MOLINK_VERSION;
  session_opts.capture = capture;

  std::shared_ptr<input_injector> input;
  if (!cfg.no_input) {
    std::string input_error;
#if defined(_WIN32)
    std::unique_ptr<input_injector> direct = make_windows_input(input_error);
    std::unique_ptr<input_injector> secure = make_windows_secure_input();
    std::unique_ptr<input_injector> created;
    if (direct && secure) {
      // The capture backend switches to "secure-desktop" while the console is
      // locked or a UAC prompt is up; input must switch with it.
      created = std::make_unique<adaptive_input>(
          std::move(direct), std::move(secure),
          [capture] { return capture->backend() == "secure-desktop"; });
    } else if (direct) {
      created = std::move(direct);
    } else {
      created = std::move(secure);
    }
#elif defined(__APPLE__)
    std::unique_ptr<input_injector> created = make_macos_input(input_error);
#else
    std::unique_ptr<input_injector> created;
#if MOLINK_HAVE_WAYLAND
    // The portal injector shares the screen-cast session the capture opened,
    // so it is only used when capture really came from the portal. Otherwise
    // XWayland (XTEST) is the correct target: that is what the picture shows.
    if (capture && capture->backend().rfind("wayland", 0) == 0) {
      created = make_wayland_input(input_error);
    }
#endif
    if (!created) created = make_x11_input(input_error);
#endif
    if (created) {
      input = std::move(created);
    } else {
      std::fprintf(stderr, "molink input: %s\n", input_error.c_str());
    }
  }
  session_opts.input = input;
  // Shared by every session and by the Windows clipboard backend: at most one
  // viewer's delayed file offer owns the host clipboard.
  session_opts.lazy = std::make_shared<lazy_clipboard>();
  if (input) {
    const display_info display = capture->current_display_info();
    if (display.input_width > 0 && display.input_height > 0) {
      input->set_display_rect(display.x, display.y, display.input_width,
                              display.input_height);
    }
  }

  std::shared_ptr<clipboard_service> clipboard;
  if (!cfg.no_clipboard) {
    std::string clipboard_error;
#if defined(_WIN32)
    std::unique_ptr<clipboard_service> created =
        make_windows_clipboard(clipboard_error);
#elif defined(__APPLE__)
    std::unique_ptr<clipboard_service> created =
        make_macos_clipboard(clipboard_error);
#else
    std::unique_ptr<clipboard_service> created =
        make_x11_clipboard(clipboard_error);
#endif
    if (created) {
      clipboard = std::move(created);
    } else {
      std::fprintf(stderr, "molink clipboard: %s\n", clipboard_error.c_str());
    }
  }
  session_opts.clipboard = clipboard;
  session_opts.device_id = identity.device_id;
  session_opts.device_name = auth->settings().device_name;
  session_opts.cert_fingerprint = tls.fingerprint;
  session_opts.tls_enabled = tls_enabled;
  session_opts.lock = lock;

  uvcpp::uvcpp_web_app app;
  session_opts.post = [&app](std::function<void()> fn) { app.post(std::move(fn)); };
  session_opts.loop = app.loop();
  app.set_host(cfg.host)
      .set_port(cfg.port)
      .set_server_header(std::string(MOLINK_PRODUCT_NAME) + "/" + MOLINK_VERSION)
      .set_access_log(false)
      .set_max_body_size(1024u * 1024u);

  // Hot-swappable LAN access: the listener stays on 0.0.0.0, and when the
  // setting is off a non-loopback TCP connection is closed before HTTP parsing.
  // This is what lets the Security switch apply without restarting the app.
  app.on_connection([auth](uvcpp::uvcpp_web_conn_id,
                           uvcpp::uvcpp_tcp_client* client) {
    if (client == nullptr) return;
    std::string ip;
    int port = 0;
    client->getPeerAddrs(ip, port);
    if (is_loopback_peer(ip)) return;
    if (auth->settings().allow_remote_access) return;
    client->close();
  });

#if MOLINK_HAVE_H2_WS
  // HTTP/2 WebSocket (RFC 8441) runs on the same web port as h1: h2c uses
  // prior knowledge for cleartext peers, TLS/ALPN h2 when the listener has a
  // certificate. The extended CONNECT route below feeds the same
  // session_controller as h1/h3.
  app.set_http2_enabled(true).set_h2c_enabled(true);
#endif

  const std::string web_root = resolve_web_root(cfg);
  auto bound_port = std::make_shared<std::atomic<int>>(cfg.port);
  auto server_client_state =
      std::make_shared<server_client>(auth, bound_port, MOLINK_VERSION);
  auto discovery = std::make_shared<discovery_service>(
      auth, identity.device_id, cfg.port);
  auto ui_preferences = std::make_shared<ui_store>();
  std::string ui_error;
  if (!ui_preferences->load(ui_error)) {
    std::fprintf(stderr, "molink ui preferences: %s\n", ui_error.c_str());
  }

  api_deps deps;
  {
    // Detect the install shape once: the asset choice must match the running
    // artifact (AppImage vs deb vs rpm, installed vs portable on Windows).
    update_settings update_options;
    update_options.current_version = MOLINK_VERSION;
    std::string update_core_path;
    update_options.env =
        update_service::detect_environment(cfg.parent_pid, &update_core_path);
    update_options.core_path = update_core_path;
    const char* appimage = std::getenv("APPIMAGE");
    if (appimage != nullptr) update_options.appimage_path = appimage;
    update_options.parent_pid = cfg.parent_pid;
    update_options.request_exit = [&app] {
      begin_shutdown();
      g_stop = 1;
      app.stop();
    };
    deps.updater =
        std::make_shared<update_service>(std::move(update_options));
  }
  deps.bound_port = bound_port;
  deps.tls_enabled = tls_enabled;
  deps.ui = ui_preferences;
  deps.discovery = discovery;
  deps.port_forward = port_forward_manager_state;
  deps.serve_web = !web_root.empty();
  deps.registry = registry;
  deps.capture = capture;
  deps.input = input;
  deps.clipboard = clipboard;
  deps.device_id = identity.device_id;
  deps.cert_fingerprint = tls.fingerprint;
  if (!tls.cert_path.empty()) {
    std::ifstream cert_file(tls.cert_path, std::ios::binary);
    if (cert_file) {
      deps.tls_cert_pem.assign(std::istreambuf_iterator<char>(cert_file),
                               std::istreambuf_iterator<char>());
    }
  }
  deps.client_token = client_token;
  deps.auth = auth;
  deps.access_requests = access_requests;
  deps.chat = chat;
  deps.audio = audio;
  deps.call = call;
  deps.server = server_client_state;
  deps.lock = lock;
  deps.network = network;
  deps.config = cfg;
  deps.started_ms = started_ms;
  deps.session_type = molink::display::session_type_name(session_type);
  deps.http2_available = app.h2c_enabled();
  deps.tile_size = capture_opts.tile_size;
  deps.change_threshold = capture_opts.change_threshold;
  // Port forwarding is a host capability: off unless the local user enabled
  // it. Read live so the next forward-open sees a settings change.
  session_opts.port_forward_enabled = [auth] {
    return auth->settings().port_forward_enabled;
  };
  session_opts.network = network;
  session_opts.chat = chat;
  session_opts.audio = audio;
  session_opts.call = call;
  session_opts.voice = voice;
  session_opts.bound_port = bound_port;
  session_opts.http2_available = deps.http2_available;
  session_opts.tile_size = capture_opts.tile_size;
  // `--no-compress` disables zlib everywhere, including the send-thread tile
  // deflate added for issue #177.
  session_opts.tile_compress_allowed = !cfg.no_compress;

  // The QUIC listener starts on the app loop after start(), so capability
  // reporting and the welcome read a shared flag instead of a copied bool.
  auto quic_available = std::make_shared<std::atomic<bool>>(false);
  auto http3_available = std::make_shared<std::atomic<bool>>(false);
  // Whether this build/host can run QUIC at all. Distinct from "currently
  // listening": with remote access off the listener binds loopback, so it is
  // on but not reachable from the network.
  auto quic_supported = std::make_shared<std::atomic<bool>>(false);
  // WebTransport runs on its own h3 endpoint with a short-lived certificate:
  // a browser only accepts a self-signed certificate through
  // serverCertificateHashes when it is valid for at most fourteen days.
#if MOLINK_HAVE_WEBTRANSPORT
  auto webtransport_available = std::make_shared<std::atomic<bool>>(false);
  const tls_identity wt_tls = load_or_create_webtransport_identity(
      config_directory(), identity.device_id + "-webtransport");
  session_opts.webtransport_available = webtransport_available;
  if (wt_tls.ok()) {
    session_opts.webtransport_fingerprint = wt_tls.fingerprint;
  } else if (!wt_tls.error.empty()) {
    std::fprintf(stderr, "molink webtransport: %s\n", wt_tls.error.c_str());
  }
#endif
  deps.quic_available = quic_available;
  deps.http3_available = http3_available;
  session_opts.quic_available = quic_available;
  session_opts.http3_available = http3_available;
  // A QUIC client has no URL to put a token in: it opens a stream and sends
  // the same hello JSON as a browser, so the controller starts unauthenticated
  // and authenticates on that first text message.
  auto quic_sessions = std::make_shared<quic_listener>(
      app.loop(), tls.cert_path, tls.key_path,
      [registry, session_opts](std::shared_ptr<stream_transport> transport) {
        auto controller = std::make_shared<session_controller>(
            registry, std::move(transport), session_opts);
        controller->start(nullptr);
      });
  auto tcp_available = std::make_shared<std::atomic<bool>>(false);
  deps.tcp_available = tcp_available;
  session_opts.tcp_available = tcp_available;
  // TCP can see the peer address, so it binds the configured interface and
  // enforces the remote-access switch per connection instead of rebinding.
  auto tcp_sessions = std::make_shared<tcp_listener>(
      app.loop(), tls.cert_path, tls.key_path,
      [registry, session_opts, auth](
                      std::shared_ptr<stream_transport> transport) {
        if (!auth->settings().allow_remote_access &&
            !is_loopback_peer(transport->peer_ip())) {
          transport->close(transport_close::policy,
                           "LAN access disabled");
          return;
        }
        auto controller = std::make_shared<session_controller>(
            registry, std::move(transport), session_opts);
        controller->start(nullptr);
      });

  auto http3_sessions = std::make_shared<h3_ws_listener>(
      app.loop(), tls.cert_path, tls.key_path,
      [registry, session_opts](std::shared_ptr<session_transport> transport) {
        auto controller = std::make_shared<session_controller>(
            registry, std::move(transport), session_opts);
        controller->start(nullptr);
      },
      [&app](std::function<void()> fn) { app.post(std::move(fn)); });
#if MOLINK_HAVE_WEBTRANSPORT
  auto webtransport_sessions = std::make_shared<h3_ws_listener>(
      app.loop(), wt_tls.cert_path, wt_tls.key_path,
      [registry, session_opts](std::shared_ptr<session_transport> transport) {
        auto controller = std::make_shared<session_controller>(
            registry, std::move(transport), session_opts);
        controller->start(nullptr);
      },
      [&app](std::function<void()> fn) { app.post(std::move(fn)); });
#endif
  deps.on_access_changed = [quic_sessions, quic_available, quic_supported,
                            http3_sessions, http3_available,
#if MOLINK_HAVE_WEBTRANSPORT
                            webtransport_sessions, webtransport_available,
                            wt_ok = wt_tls.ok(),
#endif
                            network = session_opts.network,
                            bind_host = cfg.host,
                            quic_port = cfg.quic_port,
                            http3_port = cfg.http3_port](bool allow_remote) {
    if (!quic_supported->load()) return;
    quic_sessions->stop();
    const std::string ip =
        allow_remote ? bind_host : std::string("127.0.0.1");
    std::string error;
    if (quic_sessions->start(ip, quic_port, error)) {
      quic_available->store(true);
    } else {
      quic_available->store(false);
      std::fprintf(stderr, "molink quic: %s\n", error.c_str());
    }
    if (http3_sessions) {
      http3_sessions->stop();
      std::string http3_error;
      if (http3_sessions->start(ip, http3_port, http3_error)) {
        http3_available->store(true);
      } else {
        http3_available->store(false);
      }
    }
#if MOLINK_HAVE_WEBTRANSPORT
    if (webtransport_sessions) {
      webtransport_sessions->stop();
      webtransport_available->store(false);
      if (wt_ok) {
        std::string wt_error;
        // Its own port: the certificate is a different, short-lived one.
        if (webtransport_sessions->start(ip, kDefaultWebTransportPort,
                                         wt_error)) {
          webtransport_available->store(true);
          if (network) {
            network->webtransport_port.store(kDefaultWebTransportPort);
          }
        } else {
          std::fprintf(stderr, "molink webtransport: %s\n",
                       wt_error.c_str());
        }
      }
    }
#endif
  };

  auto p2p = std::make_shared<p2p_manager>(
      app.loop(),
      [&app](std::function<void()> fn) { app.post(std::move(fn)); },
      server_client_state, registry, session_opts);

  // Remote terminal. The manager is host-global so a viewer disconnect only
  // detaches: the PTY keeps running and its output keeps filling the ring for
  // `term-attach`. The timer drains every session even with no viewer, which
  // is also what prevents a full PTY from blocking the child.
  auto terminal = std::make_shared<terminal_service>();
  auto terminal_timer = std::make_unique<uvcpp::uvcpp_timer>(app.loop());
  if (terminal_timer->init() == 0) {
    terminal_timer->start(
        [terminal](uvcpp::uvcpp_timer*) { terminal->poll(); }, 8, 8);
  } else {
    terminal_timer.reset();
  }

  register_http_routes(app, deps);
  app.websocket("/ws/session", make_ws_handler(registry, session_opts));
#if MOLINK_HAVE_H2_WS
  // The same endpoint on an HTTP/2 or HTTP/3 extended CONNECT. The route
  // table is separate from the h1 Upgrade table, so both stay available.
  app.websocket_connect(
      "/ws/session",
      [registry, session_opts](uvcpp::uvcpp_web_ws_request& request,
                               uvcpp::uvcpp_web_ws_session& session) {
        auto transport = std::make_shared<web_ws_transport>(
            session.transport() == uvcpp::uvcpp_http_version::HVER_30
                ? "http3"
                : "http2");
        transport->set_peer(request.peer_ip(), request.peer_port());
        auto controller =
            std::make_shared<session_controller>(registry, transport,
                                                 session_opts);
        transport->attach(&session);
        const std::string* token = request.query("token");
        controller->start(token);
      });
#endif
  // Read live on every attempt, so a host_only change applies to the next
  // outbound session instead of needing a restart.
  auto host_only_mode = [auth] { return auth->settings().host_only; };
  app.websocket("/ws/connect", make_connect_handler(
      p2p, [&app](std::function<void()> fn) { app.post(std::move(fn)); },
      host_only_mode, port_forward_manager_state));
  // Typed-IP sessions go through this core as well, so AV1 patches can be
  // decoded before they reach the page.
  app.websocket("/ws/direct", make_direct_handler(
      [&app](std::function<void()> fn) { app.post(std::move(fn)); },
      app.loop(), host_only_mode, port_forward_manager_state));
  // Host terminal. Registered even when the setting is off: the handler
  // answers `terminal_disabled` and logs the rejection, which tells a client
  // apart from a missing endpoint.
  app.websocket("/ws/terminal", make_terminal_handler(terminal, auth));

  if (!web_root.empty()) {
    uvcpp::uvcpp_web_static_options static_options;
    static_options.index_files = {"index.html"};
    // Asset names are content-hashed, but index.html still needs a
    // revalidation on every launch.
    static_options.cache_control = "no-cache";
    app.serve_static("/", web_root, static_options);
  }

  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);

#if UVCPP_OPENSSL_ENABLE
  if (tls_enabled) {
    app.enable_ssl(tls.cert_path, tls.key_path);
    if (!app.ssl_error().empty()) {
      std::fprintf(stderr, "molink tls: %s\n", app.ssl_error().c_str());
    }
    // h2c is disabled in this build; advertising h2 over TLS would make a
    // browser negotiate a protocol the router does not serve. Offer only
    // HTTP/1.1 (WSS rides on it) unless h2 becomes available.
    if (app.ssl_context() != nullptr) {
      if (app.h2c_enabled()) {
        app.ssl_context()->set_alpn_select_protos({"h2", "http/1.1"});
      } else {
        app.ssl_context()->set_alpn_select_protos({"http/1.1"});
      }
    }
  }
#endif

  // libuvcpp's start() returns once the loop is running; the stop below must
  // wait for the shutdown path, or it would stop the service we just started.
  const int rc = app.start();
  if (rc != 0) {
    // Stop capture before returning: its thread owns a joinable std::thread,
    // and unwinding past it would call std::terminate.
    capture->stop();
    std::cerr << "molink-core: failed to listen on "
              << format_url_host(cfg.host) << ":"
              << cfg.port << " (libuv error " << rc << ")\n";
    // Machine-readable for the shells: a core they spawned lost the port to
    // one that is already running (the moLinkSession service/helper owns it).
    // They probe /api/device and adopt that core instead of waiting for a
    // ready line that will never come.
    std::cout << "{\"event\":\"busy\",\"port\":" << cfg.port << "}"
              << std::endl;
    note_exit_reason(exit_reason::listen_failed);
    log_app_exit("listen-failed", 1);
    return 1;
  }

  const int port = app.bound_port();
  bound_port->store(port);

#if UVCPP_QUIC_ENABLE
  // The QUIC endpoint creates UV handles, so it must be started on the loop
  // thread. Wait for the answer: the ready line and /api/transports advertise
  // QUIC only once it is actually accepting.
  {
    auto started = std::make_shared<std::promise<std::string>>();
    auto started_future = started->get_future();
    quic_listener* listener = quic_sessions.get();
    // QUIC peers cannot be attributed to an address through libuvcpp's API,
    // so with remote access off the listener stays on loopback instead of
    // guessing. Enabling remote access rebinds it live through
    // api_deps::on_access_changed.
    std::string bind_host =
        auth->settings().allow_remote_access ? cfg.host : "127.0.0.1";
    app.post([listener, bind_host, port = cfg.quic_port, started] {
      std::string error;
      const bool ok = listener->start(bind_host, port, error);
      started->set_value(ok ? std::string() : error);
    });
    const std::string quic_error = started_future.get();
    if (quic_error.empty()) {
      quic_supported->store(true);
      quic_available->store(true);
    } else {
      std::fprintf(stderr, "molink quic: %s\n", quic_error.c_str());
    }
  }
#endif

  // HTTP/3 WebSocket sessions (RFC 9220). Browsers that speak WS over h3 and
  // peer cores can use this door; the session controller is the same one.
  {
    auto started = std::make_shared<std::promise<std::string>>();
    auto started_future = started->get_future();
    h3_ws_listener* listener = http3_sessions.get();
    std::string bind_host =
        auth->settings().allow_remote_access ? cfg.host : "127.0.0.1";
    app.post([listener, bind_host, port = cfg.http3_port, started] {
      std::string error;
      const bool ok = listener->start(bind_host, port, error);
      started->set_value(ok ? std::string() : error);
    });
    const std::string error = started_future.get();
    if (error.empty()) {
      http3_available->store(true);
    } else {
      std::fprintf(stderr, "molink http3: %s\n", error.c_str());
    }
  }

#if MOLINK_HAVE_WEBTRANSPORT
  // WebTransport on its own endpoint: a second h3 listener with the
  // short-lived certificate a browser accepts through serverCertificateHashes.
  if (wt_tls.ok()) {
    auto started = std::make_shared<std::promise<std::string>>();
    auto started_future = started->get_future();
    h3_ws_listener* listener = webtransport_sessions.get();
    std::string bind_host =
        auth->settings().allow_remote_access ? cfg.host : "127.0.0.1";
    const int wt_port = kDefaultWebTransportPort;
    app.post([listener, bind_host, wt_port, started] {
      std::string error;
      const bool ok = listener->start(bind_host, wt_port, error);
      started->set_value(ok ? std::string() : error);
    });
    const std::string error = started_future.get();
    if (error.empty()) {
      webtransport_available->store(true);
      if (session_opts.network) {
        session_opts.network->webtransport_port.store(wt_port);
      }
    } else {
      std::fprintf(stderr, "molink webtransport: %s\n", error.c_str());
    }
  }
#endif

  {
    auto started = std::make_shared<std::promise<std::string>>();
    auto started_future = started->get_future();
    tcp_listener* listener = tcp_sessions.get();
    app.post([listener, host = cfg.host, port = cfg.tcp_data_port, started] {
      std::string error;
      const bool ok = listener->start(host, port, error);
      started->set_value(ok ? std::string() : error);
    });
    const std::string tcp_error = started_future.get();
    if (tcp_error.empty()) {
      tcp_available->store(true);
    } else {
      std::fprintf(stderr, "molink tcp: %s\n", tcp_error.c_str());
    }
  }

  // Advertise only ports whose listeners actually came up: a same-NAT peer
  // must not waste a handshake on a dead endpoint.
  server_client_state->set_data_ports(
      quic_available->load() ? network->quic_port.load() : 0,
      tcp_available->load() ? network->tcp_data_port.load() : 0);
  server_client_state->set_tls_identity(deps.tls_cert_pem, tls.fingerprint);
  server_client_state->start();
  p2p->start();
  discovery->set_web_port(port);
  {
    const app_settings current = auth->settings();
    discovery->set_enabled(current.allow_remote_access &&
                           current.discovery_enabled);
  }

  session_supervisor supervisor(app, registry, session_opts);
  supervisor.start();

  std::atomic<bool> parent_gone{false};
  std::thread parent_watch;
  if (cfg.parent_pid > 0) {
    parent_watch = std::thread([pid = cfg.parent_pid, &parent_gone] {
      while (!g_stop && !parent_gone.load()) {
        if (!process_alive(pid)) {
          parent_gone.store(true);
          note_exit_reason(exit_reason::parent_gone);
          g_stop = 1;
          return;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
      }
    });
  }

  const code_view display_code = auth->view();
  if (cfg.print_ready_json) {
    print_ready(cfg, port, auth->local_session_token(), client_token,
                capture->backend(), input ? input->backend() : "none",
                identity.device_id, deps.http2_available,
                quic_available->load(), tcp_available->load(),
                http3_available->load(), capture_opts.tile_size,
                capture_opts.change_threshold, tls_enabled,
                tls.fingerprint);
  } else {
    std::cerr << MOLINK_CORE_SERVICE << " " MOLINK_VERSION << " listening on "
              << format_url_host(cfg.host) << ":" << port << "\n"
              << "  session: " << (tls_enabled ? "wss://" : "ws://")
              << format_url_host(cfg.host) << ":" << port
              << "/ws/session\n"
              << "  health:  http://" << format_url_host(cfg.host) << ":"
              << port
              << "/healthz\n"
              << "  capture: " << capture_note << "\n"
              << "  tiles:   " << capture_opts.tile_size << " px"
              << " (change threshold " << cfg.change_threshold << ")\n"
              << "  device:  " << identity.device_id << "\n"
              << "  lock:    " << lock_timeout << " s idle\n"
              << "  quic:    " << cfg.quic_port
              << (quic_available->load() ? " (sessions)" : " (unavailable)")
              << "\n"
              << "  tcp:     " << cfg.tcp_data_port
              << (tcp_available->load() ? " (sessions)" : " (unavailable)")
              << "\n"
              << "  http3:   " << cfg.http3_port
              << (http3_available->load() ? " (sessions)" : " (unavailable)")
              << "\n"
              << "  udp:     " << cfg.udp_port << " (reserved)\n"
              << "  input:   " << (input ? input->backend() : "disabled")
              << "\n"
              << "  web:     "
              << (web_root.empty() ? "(none)" : web_root) << "\n"
              << "  code:    " << display_code.value << " ("
              << display_code.mode << ", remaining " << display_code.remaining
              << ")\n"
              << "  security: long-term code in Preferences > Security; "
              << "remote access "
              << (auth->settings().allow_remote_access ? "on" : "off")
              << "\n";
  }
  if (cfg.open_ui && !web_root.empty()) {
    // The loopback UI gate wants the per-run client token. A user clicking a
    // packaged shortcut cannot type it, so the core opens the browser with the
    // token already in the URL (this is how the desktop shell enters the UI).
    const std::string url =
        std::string(tls_enabled ? "https://" : "http://") + "127.0.0.1:" +
        std::to_string(port) + "/?client=" + client_token;
    open_in_browser(url);
  }

  while (g_stop == 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }

  // 退出流程一开始就置位：后面销毁 uvcpp 对象时，排队的 QUIC 包还会被投递进
  // 回调，那些回调不能再去碰浏览器的 ws_connection（对方的 tcp 客户端已经没了）。
  begin_shutdown();

  // Record the exit before the shutdown sequence runs: a crash or a timeout
  // while releasing capture/transport must still leave the reason behind.
  {
    const int reason = g_exit_reason.load();
    if (reason == static_cast<int>(exit_reason::parent_gone)) {
      log_app_exit("parent-gone", 0);
    } else if (reason == static_cast<int>(exit_reason::signal)) {
      const int signal_number = g_exit_signal.load();
      log_app_exit("signal", signal_number, signal_number);
    } else {
      log_app_exit("shutdown", 0);
    }
  }

  if (parent_watch.joinable()) parent_watch.join();
  supervisor.stop();
  // Close the QUIC endpoint on the loop thread before the loop goes away.
  {
    auto stopped = std::make_shared<std::promise<void>>();
    auto stopped_future = stopped->get_future();
    quic_listener* listener = quic_sessions.get();
    tcp_listener* tcp = tcp_sessions.get();
    h3_ws_listener* http3 = http3_sessions.get();
    app.post([listener, tcp, http3, stopped] {
      listener->stop();
      tcp->stop();
      http3->stop();
      stopped->set_value();
    });
    stopped_future.wait_for(std::chrono::seconds(2));
  }
  discovery->set_enabled(false);
  capture->stop();
  clipboard.reset();
#if defined(_WIN32)
  // Stop the helper only on a real exit. It is started above when the user
  // asked for it, and the app's own lifetime defines when it is no longer
  // needed. The Linux systemd unit is managed by the user manager instead.
  stop_session_service(service_error);
#endif
  p2p->stop();
  server_client_state->stop();
  // Stop the HTTP/3 listeners while their loop is still alive: the listener's
  // destructor stops a QUIC server, which calls back into that loop. When they
  // were released from the web app's captured route handlers -- after the loop
  // was gone -- every exit dumped core (SIGSEGV in uvcpp_loop::stop).
  http3_sessions->stop();
#if MOLINK_HAVE_WEBTRANSPORT
  webtransport_sessions->stop();
#endif
  app.stop();
  app.join();
  return 0;
}
