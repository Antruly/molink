// Experimental secure-desktop helper for Windows.
//
// The LocalSystem service launches this binary in the active console session.
// It switches its thread onto the current input desktop (Winlogon for lock /
// UAC), captures BGRA frames and injects input there. It also supervises
// molink-core.exe (see core_supervisor.cpp): a running core is adopted, and a
// crashed core is restarted with backoff. The secure-desktop pipe itself is
// still experimental until validated on a real Windows machine.
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wtsapi32.h>
#include <userenv.h>
#include <sddl.h>

#include <atomic>
#include <algorithm>
#include <fstream>
#include <functional>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "core_supervisor.h"
#include "service_paths.h"
#include "platform/helper_protocol.h"

namespace {

// WTSINFOEX is how the helper tells a locked session from the user's own
// desktop, but mingw-w64 (the Win7 x86 kit uses GCC 13 with mingw-w64 11)
// does not declare WTSINFOEXW, WTSSessionInfoEx or WTS_SESSIONSTATE_LOCK.
// Windows 7 has them, so carry the documented layout and values here rather
// than depending on a newer header set.
struct wtsinfoex_level1 {
  ULONG SessionId;
  WTS_CONNECTSTATE_CLASS SessionState;
  LONG SessionFlags;
  WCHAR WinStationName[WINSTATIONNAME_LENGTH + 1];
  WCHAR UserName[USERNAME_LENGTH + 1];
  WCHAR DomainName[DOMAIN_LENGTH + 1];
  LARGE_INTEGER LogonTime;
  LARGE_INTEGER LogoffTime;
  LARGE_INTEGER LastInputTime;
  LARGE_INTEGER CurrentTime;
  DWORD IncomingBytes;
  DWORD OutgoingBytes;
  DWORD IncomingFrames;
  DWORD OutgoingFrames;
  DWORD IncomingCompressedBytes;
  DWORD OutgoingCompressedBytes;
};

struct wtsinfoex {
  DWORD Level;
  wtsinfoex_level1 Data;
};

// WTS_INFO_CLASS value and SessionFlags states (wtsapi32.h on recent SDKs).
constexpr int kWTSSessionInfoEx = 25;
constexpr LONG kWTSLocked = 0;    // WTS_SESSIONSTATE_LOCK
constexpr LONG kWTSUnlocked = 1;  // WTS_SESSIONSTATE_UNLOCK
static_assert(kWTSLocked != kWTSUnlocked, "lock and unlock must differ");

// Each pipe thread must track its own desktop: SetThreadDesktop only affects
// the calling thread, and a shared handle made the input thread believe it had
// already switched when the capture thread changed desktops.
thread_local HDESK g_desktop = nullptr;

/// Pipes this helper serves. Both products install the same helper build, and
/// Windows treats two CreateNamedPipeW calls with one name as two instances of
/// one pipe: a shared name lets one product's `quit` wake the other's helper,
/// which then stops its own core (#560). Set from the service name in wmain.
std::wstring g_secure_pipe(molink::terminal_bridge::kPipeName);
std::wstring g_secure_input_pipe(molink::terminal_bridge::kInputPipeName);

/// The service that launched us passes `--name <service>`; without it the
/// helper behaves exactly like the pre-isolation full-product helper.
std::wstring g_service_name = molink::service_paths::kDefaultServiceName;
molink::service_paths::paths g_paths;
std::wstring g_log_path;

/// Scan all arguments so the order of `--name` does not matter. The service
/// builds the command line, but a manual launch should work too.
void parse_service_name(int argc, wchar_t** argv) {
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--name") == 0) {
      if (i + 1 < argc && argv[i + 1][0] != L'\0') {
        g_service_name = argv[++i];
      }
    } else if (wcsncmp(argv[i], L"--name=", 7) == 0 &&
               argv[i][7] != L'\0') {
      g_service_name = argv[i] + 7;
    }
  }
}

void log_line(const std::string& message) {
  if (g_log_path.empty()) return;
  std::ofstream out(g_log_path.c_str(), std::ios::app);
  if (out) out << message << "\n";
}

// GDI virtualization: an unaware process sees a 2560x1440 screen at 150%
// scaling as 1707x960, and BitBlt returns that scaled bitmap. The helper is a
// separate process from molink-core, so the core's DPI setup does not apply
// here: without this call the session reports and streams logical pixels.
// Match molink-core: per-monitor v2, then per-monitor, then Win7 system DPI.
void enable_physical_pixels() {
  using set_dpi_ctx_fn = BOOL(WINAPI*)(void*);
  using set_dpi_awareness_fn = HRESULT(WINAPI*)(int);
  bool ok = false;
  if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    auto set_ctx = reinterpret_cast<set_dpi_ctx_fn>(
        GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (set_ctx != nullptr) {
      // PER_MONITOR_AWARE_V2 = -4
      ok = set_ctx(reinterpret_cast<void*>(-4)) != FALSE;
    }
  }
  if (!ok) {
    // Load shcore explicitly: it is not mapped into every process, so
    // GetModuleHandle would miss it on Windows 8.1.
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore != nullptr) {
      auto set_awareness = reinterpret_cast<set_dpi_awareness_fn>(
          GetProcAddress(shcore, "SetProcessDpiAwareness"));
      if (set_awareness != nullptr) {
        // PROCESS_PER_MONITOR_DPI_AWARE = 2
        ok = SUCCEEDED(set_awareness(2));
      }
    }
  }
  if (!ok) SetProcessDPIAware();
}

std::string utf8(const wchar_t* text) {
  if (text == nullptr) return {};
  const int size = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
                                       nullptr, nullptr);
  if (size <= 1) return {};
  std::string out(static_cast<std::size_t>(size - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), size, nullptr, nullptr);
  return out;
}

std::string object_name(HANDLE object) {
  wchar_t name[256] = {};
  DWORD needed = 0;
  if (object == nullptr ||
      !GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name),
                                 &needed)) {
    return "?";
  }
  return utf8(name);
}

bool open_input_desktop(std::string& err) {
  log_line("start: station=" +
           object_name(GetProcessWindowStation()) + " thread-desktop=" +
           object_name(GetThreadDesktop(GetCurrentThreadId())));
  g_desktop = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (g_desktop == nullptr) {
    g_desktop = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS |
                                               DESKTOP_WRITEOBJECTS |
                                               DESKTOP_SWITCHDESKTOP);
  }
  if (g_desktop == nullptr) {
    const DWORD code = GetLastError();
    log_line("OpenInputDesktop failed: " + std::to_string(code));
    err = "OpenInputDesktop failed";
    return false;
  }
  log_line("input desktop=" + object_name(g_desktop));
  if (!SetThreadDesktop(g_desktop)) {
    err = "SetThreadDesktop failed";
    return false;
  }
  return true;
}

bool refresh_input_desktop() {
  // GENERIC_ALL matches what other secure-desktop injectors request; the
  // smaller mask made SetThreadDesktop succeed but SendInput report access
  // denied.
  HDESK current = OpenInputDesktop(0, FALSE, GENERIC_ALL);
  if (current == nullptr) {
    current = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS |
                                            DESKTOP_WRITEOBJECTS |
                                            DESKTOP_SWITCHDESKTOP);
  }
  if (current == nullptr) {
    log_line("OpenInputDesktop failed: " + std::to_string(GetLastError()));
    return false;
  }
  if (g_desktop == nullptr) {
    g_desktop = current;
    return SetThreadDesktop(current) != 0;
  }
  wchar_t old_name[256] = {};
  wchar_t new_name[256] = {};
  DWORD needed = 0;
  GetUserObjectInformationW(g_desktop, UOI_NAME, old_name, sizeof(old_name),
                            &needed);
  GetUserObjectInformationW(current, UOI_NAME, new_name, sizeof(new_name),
                            &needed);
  bool same_name = _wcsicmp(old_name, new_name) == 0;
  if (same_name) {
    // Two different desktops can carry the same name. The lock screen and the
    // logon UI are both "Winlogon": the handle that captures the lock screen
    // shows black once the logon page takes over, while input still works.
    // Re-open the desktop periodically even when the name is unchanged so the
    // DC follows the desktop that is really in front.
    static thread_local ULONGLONG last_forced = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last_forced < 2000) {
      CloseDesktop(current);
      return true;
    }
    last_forced = now;
  }
  if (!SetThreadDesktop(current)) {
    CloseDesktop(current);
    log_line(std::string("SetThreadDesktop failed for ") + utf8(new_name) +
             ": " + std::to_string(GetLastError()));
    return false;
  }
  CloseDesktop(g_desktop);
  g_desktop = current;
  // A periodic re-open of the same-named desktop is routine; only a real
  // desktop change is worth a log line.
  if (!same_name) log_line("desktop -> " + utf8(new_name));
  return true;
}

/// Whether the console session is locked. The logon UI (after the lock screen
/// is dismissed) reports the normal "Default" desktop on some builds, so the
/// desktop name alone cannot tell the secure desktop from the user's own.
bool session_locked() {
  LPWSTR buffer = nullptr;
  DWORD bytes = 0;
  const DWORD session = WTSGetActiveConsoleSessionId();
  if (session == 0xFFFFFFFF) return false;
  const auto info_class = static_cast<WTS_INFO_CLASS>(kWTSSessionInfoEx);
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session,
                                   info_class, &buffer, &bytes)) {
    return false;
  }
  bool locked = false;
  const auto* info = reinterpret_cast<const wtsinfoex*>(buffer);
  if (info != nullptr && info->Level == 1) {
    // WTS_SESSIONSTATE_LOCK is 0 and UNLOCK is 1, despite what the current
    // Microsoft documentation page says.
    locked = info->Data.SessionFlags == kWTSLocked;
  }
  WTSFreeMemory(buffer);
  return locked;
}

std::string desktop_json() {
  wchar_t name[256] = {};
  DWORD needed = 0;
  GetUserObjectInformationW(g_desktop, UOI_NAME, name, sizeof(name), &needed);
  HDC screen = GetDC(nullptr);
  const int dpi = screen != nullptr ? GetDeviceCaps(screen, LOGPIXELSX) : 0;
  if (screen != nullptr) ReleaseDC(nullptr, screen);
  char buffer[512] = {};
  std::snprintf(buffer, sizeof(buffer),
                R"({"ok":true,"desktop":"%s","locked":%d,"width":%d,)"
                R"("height":%d,"dpi":%d})",
                utf8(name).c_str(), session_locked() ? 1 : 0,
                GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                dpi);
  return buffer;
}

// GDI binds the screen DC to the desktop the thread first uses. After a
// Winlogon <-> Default switch the old thread's DC is stale, so capture again
// on a fresh thread that binds to the current input desktop.
/// A remote viewer should never see a black screen because the monitor went to
/// sleep. Throttled: capture runs up to 8 times a second.
void ensure_display_awake() {
  static std::atomic<uint64_t> last{0};
  const uint64_t now = GetTickCount64();
  if (now - last.load() < 5000) return;
  last.store(now);
  SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED |
                          ES_SYSTEM_REQUIRED);
  SendNotifyMessageW(HWND_BROADCAST, WM_SYSCOMMAND, SC_MONITORPOWER, -1);
}

bool capture_on_thread(std::vector<uint8_t>& out, int& width, int& height,
                       std::string& err) {
  ensure_display_awake();
  HDC screen = GetDC(nullptr);
  if (screen == nullptr) {
    err = "GetDC failed";
    return false;
  }
  width = GetDeviceCaps(screen, HORZRES);
  height = GetDeviceCaps(screen, VERTRES);
  HDC memory = CreateCompatibleDC(screen);
  HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
  if (memory == nullptr || bitmap == nullptr) {
    if (memory) DeleteDC(memory);
    if (bitmap) DeleteObject(bitmap);
    ReleaseDC(nullptr, screen);
    err = "bitmap allocation failed";
    return false;
  }
  HGDIOBJ old = SelectObject(memory, bitmap);
  // Plain SRCCOPY: CAPTUREBLT forces DWM to compose for every grab, which
  // makes the host cursor blink and costs latency. DWM's composed desktop is
  // already in the screen DC on current Windows versions.
  bool blitted = BitBlt(memory, 0, 0, width, height, screen, 0, 0,
                        SRCCOPY) != 0;
  if (!blitted) {
    err = "BitBlt failed: " + std::to_string(GetLastError());
  }
  BITMAPINFO info{};
  info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  info.bmiHeader.biWidth = width;
  info.bmiHeader.biHeight = -height;
  info.bmiHeader.biPlanes = 1;
  info.bmiHeader.biBitCount = 32;
  info.bmiHeader.biCompression = BI_RGB;
  out.resize(static_cast<std::size_t>(width) * height * 4);
  const int lines = blitted ? GetDIBits(memory, bitmap, 0, height, out.data(),
                                        &info, DIB_RGB_COLORS)
                            : 0;
  SelectObject(memory, old);
  DeleteObject(bitmap);
  DeleteDC(memory);
  ReleaseDC(nullptr, screen);
  if (!blitted || lines != height) {
    if (blitted && lines != height) {
      log_line("GetDIBits returned " + std::to_string(lines) + " of " +
               std::to_string(height) + " lines");
    }
    err = "BitBlt/GetDIBits failed";
    return false;
  }
  return true;
}

bool capture(std::vector<uint8_t>& out, int& width, int& height,
             std::string& err) {
  if (capture_on_thread(out, width, height, err)) return true;
  bool ok = false;
  std::string second_error;
  std::thread retry([&] {
    HDESK desktop = OpenInputDesktop(0, FALSE,
                                     DESKTOP_READOBJECTS |
                                         DESKTOP_WRITEOBJECTS |
                                         DESKTOP_SWITCHDESKTOP);
    if (desktop == nullptr) {
      second_error = "OpenInputDesktop failed";
      return;
    }
    if (!SetThreadDesktop(desktop)) {
      second_error = "SetThreadDesktop failed";
      CloseDesktop(desktop);
      return;
    }
    ok = capture_on_thread(out, width, height, second_error);
    CloseDesktop(desktop);
  });
  retry.join();
  if (!ok) {
    err = second_error.empty() ? err : second_error;
    static std::atomic<uint64_t> last_log{0};
    const uint64_t now = GetTickCount64();
    if (now - last_log.exchange(now) > 10000) {
      log_line("capture failed: " + err);
    }
  }
  return ok;
}

void send_key(WORD vk, WORD scan, bool down, bool extended) {
  INPUT input{};
  input.type = INPUT_KEYBOARD;
  if (scan != 0) {
    // Physical injection: the scan code selects the key position, so the
    // host layout decides only which character it produces. wVk is filled
    // for applications that read it.
    input.ki.wVk =
        static_cast<WORD>(MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX));
    input.ki.wScan = scan;
    input.ki.dwFlags |= KEYEVENTF_SCANCODE;
  } else {
    input.ki.wVk = vk;
    input.ki.wScan =
        static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  }
  if (!down) input.ki.dwFlags |= KEYEVENTF_KEYUP;
  // Numpad Enter/Divide and the navigation-block keys are E0-prefixed; without
  // this the target sees the main Enter or the wrong editing key.
  if (extended) input.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
  if (SendInput(1, &input, sizeof(input)) != 1) {
    log_line("SendInput key " + std::to_string(vk) + "/" +
             std::to_string(scan) + " failed: " +
             std::to_string(GetLastError()));
  }
}

void send_unicode(const std::wstring& text) {
  for (wchar_t ch : text) {
    INPUT inputs[2]{};
    inputs[0].type = INPUT_KEYBOARD;
    inputs[0].ki.wScan = ch;
    inputs[0].ki.dwFlags = KEYEVENTF_UNICODE;
    inputs[1] = inputs[0];
    inputs[1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
    SendInput(2, inputs, sizeof(INPUT));
  }
}

std::string handle_line(const std::string& line, std::vector<uint8_t>& frame,
                        int& width, int& height) {
  // Opening the input desktop for every command (each mouse move included)
  // made the host cursor blink and added latency. The capture command runs
  // continuously, so a desktop switch is still noticed within a few frames.
  // Per-thread: the capture pipe and the input pipe each own their own
  // desktop handle. A shared timestamp let the capture thread's refresh
  // suppress the input thread's, leaving input on Winlogon after unlock.
  static thread_local ULONGLONG last_desktop_refresh = 0;
  const ULONGLONG now = GetTickCount64();
  if (line != "quit" && now - last_desktop_refresh >= 250) {
    last_desktop_refresh = now;
    refresh_input_desktop();
  }
  if (line == "info") return desktop_json();
  if (line == "capture") {
    std::string err;
    if (!capture(frame, width, height, err)) {
      return R"({"ok":false,"error":")" + err + R"("})";
    }
    char header[128] = {};
    std::snprintf(header, sizeof(header), "FRAME %d %d %zu\n", width, height,
                  frame.size());
    std::string reply = header;
    reply.append(reinterpret_cast<const char*>(frame.data()), frame.size());
    return reply;
  }
  if (line.rfind("move ", 0) == 0) {
    int x = 0;
    int y = 0;
    if (std::sscanf(line.c_str(), "move %d %d", &x, &y) == 2) {
      SetCursorPos(x, y);
      return R"({"ok":true})";
    }
    return R"({"ok":false,"error":"bad move"})";
  }
  if (line.rfind("button ", 0) == 0 || line.rfind("key ", 0) == 0 ||
      line.rfind("text ", 0) == 0) {
    log_line("cmd " + line.substr(0, 80));
  }
  if (line.rfind("button ", 0) == 0) {
    int button = 0;
    int down = 1;
    std::sscanf(line.c_str(), "button %d %d", &button, &down);
    DWORD flag = MOUSEEVENTF_LEFTDOWN;
    if (!down) flag = MOUSEEVENTF_LEFTUP;
    if (button == 2) flag = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
    if (button == 3) flag = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flag;
    if (SendInput(1, &input, sizeof(input)) != 1) {
      log_line("SendInput button failed: " + std::to_string(GetLastError()));
    }
    return R"({"ok":true})";
  }
  if (line.rfind("wheel ", 0) == 0) {
    int dx = 0;
    int dy = 0;
    std::sscanf(line.c_str(), "wheel %d %d", &dx, &dy);
    if (dy != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_WHEEL;
      // The wire protocol says dy > 0 scrolls down, while Win32 treats a
      // positive wheel delta as scrolling up. Keep this in step with
      // backend/src/input/windows_input.cpp.
      input.mi.mouseData = static_cast<DWORD>(-dy * WHEEL_DELTA);
      SendInput(1, &input, sizeof(input));
    }
    if (dx != 0) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
      input.mi.mouseData = static_cast<DWORD>(dx * WHEEL_DELTA);
      SendInput(1, &input, sizeof(input));
    }
    return R"({"ok":true})";
  }
  if (line == "release-all") {
    for (WORD vk : {VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN, VK_RWIN}) {
      INPUT input{};
      input.type = INPUT_KEYBOARD;
      input.ki.wVk = vk;
      input.ki.dwFlags = KEYEVENTF_KEYUP;
      SendInput(1, &input, sizeof(input));
    }
    for (DWORD flag : {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_MIDDLEUP,
                       MOUSEEVENTF_RIGHTUP}) {
      INPUT input{};
      input.type = INPUT_MOUSE;
      input.mi.dwFlags = flag;
      SendInput(1, &input, sizeof(input));
    }
    return R"({"ok":true})";
  }
  if (line.rfind("key ", 0) == 0) {
    int vk = 0;
    int down = 1;
    int extended = 0;
    int scan = 0;
    // An older core sends three fields; keep accepting that form.
    std::sscanf(line.c_str(), "key %d %d %d %d", &vk, &down, &extended, &scan);
    send_key(static_cast<WORD>(vk), static_cast<WORD>(scan), down != 0,
             extended != 0);
    return R"({"ok":true})";
  }
  if (line.rfind("text ", 0) == 0) {
    const std::string text = line.substr(5);
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.data(),
                                         static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(),
                        static_cast<int>(text.size()), wide.data(), size);
    send_unicode(wide);
    return R"({"ok":true})";
  }
  if (line == "quit") return R"({"ok":true,"quit":true})";
  return R"({"ok":false,"error":"unknown command"})";
}

// ---- terminal bridge -------------------------------------------------------
//
// A service-hosted core cannot start a shell as the console user: its own
// token belongs to the service account. The helper already runs in the
// interactive session and has SeTcbPrivilege, so it does the spawn with
// WTSQueryUserToken and forwards PTY bytes over this same pipe.
//
// ConPTY is resolved at runtime instead of linked: the Win7 x86 helper must
// still load on Windows 7, where kernel32 has no CreatePseudoConsole export.
// A static import would make the whole helper fail to start there.
#ifndef PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE
// ProcThreadAttributeValue(22, FALSE, TRUE, FALSE)
#define PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE 0x00020016
#endif

using create_pseudo_console_fn =
    HRESULT(WINAPI*)(COORD, HANDLE, HANDLE, DWORD, HANDLE*);
using resize_pseudo_console_fn = HRESULT(WINAPI*)(HANDLE, COORD);
using close_pseudo_console_fn = VOID(WINAPI*)(HANDLE);

struct conpty_api {
  create_pseudo_console_fn create = nullptr;
  resize_pseudo_console_fn resize = nullptr;
  close_pseudo_console_fn close = nullptr;
};

const conpty_api* conpty_api_instance() {
  static const conpty_api api = [] {
    conpty_api found;
    HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    if (kernel == nullptr) return found;
    found.create = reinterpret_cast<create_pseudo_console_fn>(
        GetProcAddress(kernel, "CreatePseudoConsole"));
    found.resize = reinterpret_cast<resize_pseudo_console_fn>(
        GetProcAddress(kernel, "ResizePseudoConsole"));
    found.close = reinterpret_cast<close_pseudo_console_fn>(
        GetProcAddress(kernel, "ClosePseudoConsole"));
    return found;
  }();
  if (api.create == nullptr || api.resize == nullptr ||
      api.close == nullptr) {
    return nullptr;
  }
  return &api;
}

int clamp_terminal_dimension(int value, int fallback) {
  if (value <= 0) return fallback;
  if (value > 1000) return 1000;
  return value;
}

std::wstring widen_utf8(const std::string& text) {
  if (text.empty()) return std::wstring();
  const int length = static_cast<int>(text.size());
  const int needed =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), length, nullptr, 0);
  if (needed <= 0) return std::wstring();
  std::wstring out(static_cast<std::size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), length, out.data(), needed);
  return out;
}

std::string utf8(const std::wstring& text) { return utf8(text.c_str()); }

/// Look a name up in a CreateEnvironmentBlock block. The block is a sequence
/// of NUL-terminated "NAME=VALUE" strings ended by a second NUL.
std::wstring environment_value(void* environment, const wchar_t* name) {
  if (environment == nullptr) return std::wstring();
  const auto* entry = static_cast<const wchar_t*>(environment);
  const std::size_t length = wcslen(name);
  while (*entry != L'\0') {
    if (_wcsnicmp(entry, name, length) == 0 && entry[length] == L'=') {
      return std::wstring(entry + length + 1);
    }
    entry += wcslen(entry) + 1;
  }
  return std::wstring();
}

std::wstring wts_string(DWORD session, WTS_INFO_CLASS info) {
  LPWSTR buffer = nullptr;
  DWORD bytes = 0;
  if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, info,
                                   &buffer, &bytes) ||
      buffer == nullptr || bytes == 0) {
    return std::wstring();
  }
  std::wstring value(buffer);
  WTSFreeMemory(buffer);
  return value;
}

void terminal_reply(HANDLE pipe, const std::string& text) {
  DWORD written = 0;
  WriteFile(pipe, text.data(), static_cast<DWORD>(text.size()), &written,
            nullptr);
}

void terminal_error(HANDLE pipe, const char* reason,
                    const std::string& message) {
  log_line(std::string("term.open failed reason=") + reason + " " + message);
  terminal_reply(pipe,
                 std::string(molink::terminal_bridge::kErrorPrefix) + "reason=" +
                     reason + " message=" + message);
}

void put_u32(unsigned char* out, std::uint32_t value) {
  out[0] = static_cast<unsigned char>(value & 0xff);
  out[1] = static_cast<unsigned char>((value >> 8) & 0xff);
  out[2] = static_cast<unsigned char>((value >> 16) & 0xff);
  out[3] = static_cast<unsigned char>((value >> 24) & 0xff);
}

std::uint32_t get_u32(const unsigned char* in) {
  return static_cast<std::uint32_t>(in[0]) |
         (static_cast<std::uint32_t>(in[1]) << 8) |
         (static_cast<std::uint32_t>(in[2]) << 16) |
         (static_cast<std::uint32_t>(in[3]) << 24);
}

/// Serve one `term-open` connection: start the shell as the console user, then
/// pump ConPTY bytes until the shell exits or the core disconnects.
void serve_terminal(HANDLE pipe, const std::string& request) {
  const std::size_t prefix_len = std::strlen(molink::terminal_bridge::kOpenPrefix);
  const std::string rest = request.substr(
      request.size() > prefix_len ? prefix_len : request.size());
  int cols = 0;
  int rows = 0;
  int consumed = 0;
  if (std::sscanf(rest.c_str(), " %d %d%n", &cols, &rows, &consumed) != 2) {
    terminal_error(pipe, "bad_request", "expected term-open <cols> <rows>");
    return;
  }
  std::string shell;
  if (consumed > 0 && static_cast<std::size_t>(consumed) < rest.size()) {
    shell = rest.substr(static_cast<std::size_t>(consumed));
    if (!shell.empty() && shell[0] == ' ') shell.erase(0, 1);
  }
  cols = clamp_terminal_dimension(cols, 80);
  rows = clamp_terminal_dimension(rows, 24);

  const conpty_api* api = conpty_api_instance();
  if (api == nullptr) {
    terminal_error(pipe, "terminal_unavailable",
                   "ConPTY requires Windows 10 1809 or newer");
    return;
  }

  const DWORD session = WTSGetActiveConsoleSessionId();
  if (session == 0xFFFFFFFF) {
    terminal_error(pipe, "no_active_session", "no active console session");
    return;
  }
  HANDLE token = nullptr;
  if (!WTSQueryUserToken(session, &token)) {
    terminal_error(pipe, "no_session_user",
                   "WTSQueryUserToken failed error=" +
                       std::to_string(GetLastError()));
    return;
  }

  void* environment = nullptr;
  if (!CreateEnvironmentBlock(&environment, token, FALSE)) {
    log_line("term.open environment unavailable error=" +
             std::to_string(GetLastError()));
    environment = nullptr;
  }
  std::wstring comspec = environment_value(environment, L"ComSpec");
  if (comspec.empty()) comspec = L"cmd.exe";
  const std::wstring workdir = environment_value(environment, L"USERPROFILE");

  std::wstring application;
  std::wstring command_line;
  if (shell.empty()) {
    application = comspec;
    command_line = L"\"" + comspec + L"\"";
  } else {
    command_line = widen_utf8(shell);
    if (command_line.empty()) {
      terminal_error(pipe, "bad_request", "shell command is not valid UTF-8");
      if (environment != nullptr) DestroyEnvironmentBlock(environment);
      CloseHandle(token);
      return;
    }
  }

  HANDLE in_read = nullptr;
  HANDLE in_write = nullptr;
  HANDLE out_read = nullptr;
  HANDLE out_write = nullptr;
  auto close_handle = [](HANDLE& value) {
    if (value != nullptr) {
      CloseHandle(value);
      value = nullptr;
    }
  };
  if (!CreatePipe(&in_read, &in_write, nullptr, 0) ||
      !CreatePipe(&out_read, &out_write, nullptr, 0)) {
    terminal_error(pipe, "spawn_failed",
                   "CreatePipe failed error=" +
                       std::to_string(GetLastError()));
    close_handle(in_read);
    close_handle(in_write);
    close_handle(out_read);
    close_handle(out_write);
    if (environment != nullptr) DestroyEnvironmentBlock(environment);
    CloseHandle(token);
    return;
  }

  HANDLE pc = nullptr;
  const COORD size = {static_cast<SHORT>(cols), static_cast<SHORT>(rows)};
  const HRESULT console_created =
      api->create(size, in_read, out_write, 0, &pc);
  if (FAILED(console_created) || pc == nullptr) {
    terminal_error(pipe, "spawn_failed",
                   "CreatePseudoConsole failed hr=" +
                       std::to_string(static_cast<long long>(console_created)));
    close_handle(in_read);
    close_handle(in_write);
    close_handle(out_read);
    close_handle(out_write);
    if (environment != nullptr) DestroyEnvironmentBlock(environment);
    CloseHandle(token);
    return;
  }
  // The pseudoconsole keeps its own references to these two.
  close_handle(in_read);
  close_handle(out_write);

  SIZE_T attribute_bytes = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attribute_bytes);
  std::vector<unsigned char> attribute_storage(attribute_bytes);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
      attribute_storage.data());
  bool attributes_ready =
      attribute_bytes != 0 &&
      InitializeProcThreadAttributeList(attributes, 1, 0, &attribute_bytes) != 0;
  if (attributes_ready &&
      !UpdateProcThreadAttribute(attributes, 0,
                                 PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, pc,
                                 sizeof(pc), nullptr, nullptr)) {
    DeleteProcThreadAttributeList(attributes);
    attributes_ready = false;
  }

  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = sizeof(startup);
  startup.lpAttributeList = attributes;
  PROCESS_INFORMATION process_info = {};
  std::vector<wchar_t> mutable_command(command_line.begin(),
                                       command_line.end());
  mutable_command.push_back(L'\0');
  DWORD flags = EXTENDED_STARTUPINFO_PRESENT;
  if (environment != nullptr) flags |= CREATE_UNICODE_ENVIRONMENT;
  BOOL created = FALSE;
  DWORD spawn_error = ERROR_INVALID_PARAMETER;
  if (attributes_ready) {
    created = CreateProcessAsUserW(
        token,
        application.empty() ? nullptr : application.c_str(),
        mutable_command.data(), nullptr, nullptr, FALSE, flags, environment,
        workdir.empty() ? nullptr : workdir.c_str(), &startup.StartupInfo,
        &process_info);
    spawn_error = GetLastError();
    DeleteProcThreadAttributeList(attributes);
  }
  if (!created) {
    terminal_error(pipe, "spawn_failed",
                   "CreateProcessAsUser failed error=" +
                       std::to_string(spawn_error));
    close_handle(in_write);
    close_handle(out_read);
    if (pc != nullptr) api->close(pc);
    if (environment != nullptr) DestroyEnvironmentBlock(environment);
    CloseHandle(token);
    return;
  }
  CloseHandle(process_info.hThread);
  if (environment != nullptr) DestroyEnvironmentBlock(environment);
  CloseHandle(token);

  std::wstring display_user = wts_string(session, WTSUserName);
  const std::wstring domain = wts_string(session, WTSDomainName);
  if (!domain.empty() && !display_user.empty()) {
    display_user = domain + L"\\" + display_user;
  }
  const std::string user_text = display_user.empty() ? "?" : utf8(display_user);
  log_line("term.open backend=helper user=" + user_text +
           " session=" + std::to_string(session) +
           " pid=" + std::to_string(process_info.dwProcessId));
  terminal_reply(pipe, std::string(molink::terminal_bridge::kOkPrefix) +
                           "pid=" + std::to_string(process_info.dwProcessId) +
                           " session=" + std::to_string(session) +
                           " user=" + user_text);

  std::atomic<bool> stop{false};
  // `CancelSynchronousIo` needs a real thread HANDLE. On 64-bit MinGW and MSVC
  // `std::thread::native_handle()` is one, but on 32-bit MinGW it is only the
  // thread id, so the input thread publishes a duplicate of its own handle.
  std::atomic<HANDLE> input_thread_handle{nullptr};
  std::thread input_thread([&] {
    HANDLE self = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                        GetCurrentProcess(), &self, 0, FALSE,
                        DUPLICATE_SAME_ACCESS)) {
      input_thread_handle.store(self);
    }
    std::vector<char> buffer(64 * 1024);
    while (!stop.load()) {
      DWORD read = 0;
      const BOOL ok = ReadFile(pipe, buffer.data(),
                               static_cast<DWORD>(buffer.size()), &read,
                               nullptr);
      if (!ok || read == 0) {
        // The core went away (or the message was malformed): the shell must
        // not outlive the terminal tab.
        if (!stop.load()) TerminateProcess(process_info.hProcess, 0);
        break;
      }
      const auto* bytes = reinterpret_cast<const unsigned char*>(buffer.data());
      const auto kind = static_cast<molink::terminal_bridge::to_helper>(bytes[0]);
      if (kind == molink::terminal_bridge::to_helper::input) {
        if (read > 1) {
          DWORD written = 0;
          WriteFile(in_write, buffer.data() + 1, read - 1, &written, nullptr);
        }
      } else if (kind == molink::terminal_bridge::to_helper::resize) {
        if (read >= 1 + molink::terminal_bridge::kResizePayload) {
          const COORD new_size = {
              static_cast<SHORT>(get_u32(bytes + 1)),
              static_cast<SHORT>(get_u32(bytes + 5))};
          api->resize(pc, new_size);
        }
      } else if (kind == molink::terminal_bridge::to_helper::close) {
        TerminateProcess(process_info.hProcess, 0);
        break;
      }
    }
  });

  std::vector<unsigned char> frame(
      1 + molink::terminal_bridge::kMaxFramePayload);
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(out_read, nullptr, 0, nullptr, &available, nullptr)) {
      break;
    }
    if (available != 0) {
      const DWORD chunk = static_cast<DWORD>((std::min)(
          static_cast<std::size_t>(available),
          molink::terminal_bridge::kMaxFramePayload));
      DWORD read = 0;
      if (!ReadFile(out_read, frame.data() + 1, chunk, &read, nullptr) ||
          read == 0) {
        break;
      }
      frame[0] = static_cast<unsigned char>(
          molink::terminal_bridge::from_helper::output);
      DWORD written = 0;
      if (!WriteFile(pipe, frame.data(), read + 1, &written, nullptr)) {
        TerminateProcess(process_info.hProcess, 0);
        break;
      }
      continue;
    }
    if (WaitForSingleObject(process_info.hProcess, 0) == WAIT_OBJECT_0) {
      // Let the pseudoconsole flush its last bytes before reporting exit.
      bool pending = false;
      for (int attempt = 0; attempt < 20; ++attempt) {
        DWORD left = 0;
        if (PeekNamedPipe(out_read, nullptr, 0, nullptr, &left, nullptr) &&
            left != 0) {
          pending = true;
          break;
        }
        Sleep(5);
      }
      if (!pending) break;
      continue;
    }
    Sleep(5);
  }

  stop.store(true);
  // Wake the input thread out of ReadFile(pipe).
  HANDLE reader = input_thread_handle.exchange(nullptr);
  if (reader != nullptr) {
    CancelSynchronousIo(reader);
    CloseHandle(reader);
  } else {
    // 64-bit toolchains hand out a real HANDLE here; 32-bit MinGW hands out
    // the thread id, which CancelSynchronousIo cannot use.
#if defined(_WIN64)
    CancelSynchronousIo(input_thread.native_handle());
#endif
  }
  input_thread.join();

  DWORD exit_code = 0;
  if (!GetExitCodeProcess(process_info.hProcess, &exit_code)) exit_code = 1;
  unsigned char exit_frame[1 + molink::terminal_bridge::kExitPayload] = {};
  exit_frame[0] =
      static_cast<unsigned char>(molink::terminal_bridge::from_helper::exit);
  put_u32(exit_frame + 1, static_cast<std::uint32_t>(exit_code));
  DWORD written = 0;
  WriteFile(pipe, exit_frame, static_cast<DWORD>(sizeof(exit_frame)), &written,
            nullptr);

  log_line("term.close pid=" + std::to_string(process_info.dwProcessId) +
           " code=" + std::to_string(exit_code));
  CloseHandle(process_info.hProcess);
  close_handle(in_write);
  close_handle(out_read);
  if (pc != nullptr) api->close(pc);
}

void pipe_loop(std::atomic<bool>& running) {
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)", SDDL_REVISION_1,
      &attributes.lpSecurityDescriptor, nullptr);
  std::vector<uint8_t> frame;
  while (running.load()) {
    // Several instances: the capture asks for a frame while the core's desktop
    // watcher asks which desktop is in front. A single instance made the two
    // evict each other, and a failed capture fell back to a source that cannot
    // see the secure desktop.
    HANDLE pipe = CreateNamedPipeW(
        g_secure_pipe.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 16,
        64 * 1024 * 1024, 64 * 1024 * 1024, 0, &attributes);
    if (pipe == INVALID_HANDLE_VALUE) {
      Sleep(500);
      continue;
    }
    const BOOL connected = ConnectNamedPipe(pipe, nullptr) != 0 ||
                           GetLastError() == ERROR_PIPE_CONNECTED;
    if (connected) {
      // One thread per connection. The capture (called a few times a second)
      // and the core's desktop watcher used to queue behind each other on a
      // single-threaded accept loop, and a queued capture timed out -- which
      // froze the secure-desktop picture while the page kept asking for
      // keyframes. Each thread opens its own desktop handle (thread_local).
      std::thread([pipe, &running] {
        std::vector<uint8_t> frame;
        std::vector<char> buffer(64 * 1024);
        DWORD read = 0;
        const BOOL read_ok = ReadFile(
            pipe, buffer.data(), static_cast<DWORD>(buffer.size() - 1), &read,
            nullptr);
        if (!read_ok || read == 0) {
          log_line("pipe read failed: " + std::to_string(GetLastError()) +
                   " bytes=" + std::to_string(read));
        } else {
          buffer[read] = '\0';
          const std::string command(buffer.data(), read);
          // A terminal session owns the connection for its whole lifetime
          // instead of replying once and disconnecting.
          const std::string open_prefix =
              std::string(molink::terminal_bridge::kOpenPrefix) + " ";
          std::string reply;
          if (command == molink::terminal_bridge::kOpenPrefix ||
              command.rfind(open_prefix, 0) == 0) {
            serve_terminal(pipe, command);
          } else {
            int width = 0;
            int height = 0;
            reply = handle_line(command, frame, width, height);
            DWORD written = 0;
            if (!WriteFile(pipe, reply.data(),
                           static_cast<DWORD>(reply.size()), &written,
                           nullptr)) {
              log_line("pipe write failed: " +
                       std::to_string(GetLastError()) +
                       " bytes=" + std::to_string(reply.size()));
            }
          }
          // DisconnectNamedPipe discards messages the client has not read yet.
          // Flush waits for the read to drain, so the reply is never lost.
          FlushFileBuffers(pipe);
          if (reply.find("\"quit\":true") != std::string::npos) {
            running.store(false);
          }
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
      }).detach();
      continue;
    }
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
  }
  if (attributes.lpSecurityDescriptor != nullptr) {
    LocalFree(attributes.lpSecurityDescriptor);
  }
}

void input_pipe_loop(std::atomic<bool>& running) {
  SECURITY_ATTRIBUTES attributes{};
  attributes.nLength = sizeof(attributes);
  ConvertStringSecurityDescriptorToSecurityDescriptorW(
      L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;IU)", SDDL_REVISION_1,
      &attributes.lpSecurityDescriptor, nullptr);
  std::vector<uint8_t> frame;
  while (running.load()) {
    HANDLE pipe = CreateNamedPipeW(
        g_secure_input_pipe.c_str(), PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 8, 64 * 1024,
        64 * 1024, 0, &attributes);
    if (pipe == INVALID_HANDLE_VALUE) {
      Sleep(500);
      continue;
    }
    const BOOL connected = ConnectNamedPipe(pipe, nullptr) != 0 ||
                           GetLastError() == ERROR_PIPE_CONNECTED;
    if (connected) {
      char buffer[64 * 1024] = {};
      DWORD read = 0;
      if (ReadFile(pipe, buffer, sizeof(buffer) - 1, &read, nullptr) && read > 0) {
        buffer[read] = '\0';
        int width = 0;
        int height = 0;
        const std::string reply =
            handle_line(std::string(buffer, read), frame, width, height);
        DWORD written = 0;
        WriteFile(pipe, reply.data(), static_cast<DWORD>(reply.size()),
                  &written, nullptr);
        FlushFileBuffers(pipe);
        if (reply.find("\"quit\":true") != std::string::npos) {
          running.store(false);
        }
      }
    }
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
  }
  if (attributes.lpSecurityDescriptor != nullptr) {
    LocalFree(attributes.lpSecurityDescriptor);
  }
}

// Wake a pipe server blocked in ConnectNamedPipe so its loop can observe
// running=false. Same trick molink-service uses for its session pipe.
void poke_pipe(const wchar_t* name) {
  for (int attempt = 0; attempt < 40; ++attempt) {
    HANDLE pipe = CreateFileW(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      WriteFile(pipe, "quit", 4, &written, nullptr);
      CloseHandle(pipe);
      return;
    }
    Sleep(50);
  }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  parse_service_name(argc, argv);
  wchar_t program_data[32768] = {};
  const DWORD program_data_length = GetEnvironmentVariableW(
      L"ProgramData", program_data,
      static_cast<DWORD>(std::size(program_data)));
  const std::wstring program_data_value =
      program_data_length > 0 && program_data_length < std::size(program_data)
          ? std::wstring(program_data, program_data_length)
          : std::wstring();
  g_paths = molink::service_paths::resolve(program_data_value, g_service_name);
  g_log_path = g_paths.helper_log;
  // The service name is the only runtime discriminator between the products:
  // this helper binary is shared, so a compile-time flag would name the
  // host-only pipes even when serving the full product (and vice versa).
  const bool host_only =
      molink::service_paths::is_host_only_product(g_paths.service_name);
  g_secure_pipe = molink::terminal_bridge::pipe_name(host_only);
  g_secure_input_pipe = molink::terminal_bridge::input_pipe_name(host_only);
  enable_physical_pixels();
  std::string err;
  if (!open_input_desktop(err)) {
    log_line("open_input_desktop failed: " + err);
    std::fprintf(stderr, "molink-helper: %s\n", err.c_str());
    return 1;
  }
  log_line("helper started, desktop=" + desktop_json());
  log_line("service.name=" + utf8(g_service_name.c_str()) +
           " data_dir=" + utf8(g_paths.data_dir.c_str()) +
           " supervisor=" + utf8(g_paths.supervisor_mutex.c_str()) +
           " secure_pipe=" + utf8(g_secure_pipe.c_str()) +
           " input_pipe=" + utf8(g_secure_input_pipe.c_str()));
  std::atomic<bool> running{true};

  // The helper hosts molink-core: wait for an existing core (the desktop shell
  // starts one), then restart it with backoff if it dies. Supervision ending
  // because the core exited normally does not stop the helper -- the secure
  // desktop pipes must keep working -- but a stop request or a console session
  // change does.
  molink::supervisor::restart_policy policy;
  auto core_backend =
      molink::supervisor::make_core_supervisor(running, policy, g_service_name);
  std::thread supervisor_thread([&] {
    molink::supervisor::run(*core_backend, policy);
    // Supervision can end on its own (a normal core exit, or the restart
    // budget ran out). The helper still serves the secure desktop, so keep
    // watching for a service/session stop; that is what makes the helper exit
    // promptly instead of being terminated by the service's timeout.
    while (!core_backend->stopping()) Sleep(250);
    running.store(false);
    poke_pipe(g_secure_pipe.c_str());
    poke_pipe(g_secure_input_pipe.c_str());
  });

  std::thread input_thread(input_pipe_loop, std::ref(running));
  pipe_loop(running);
  // A "quit" on the secure pipe only ends that server; wake the input pipe and
  // let the supervisor stop the core before this process goes away.
  running.store(false);
  poke_pipe(g_secure_input_pipe.c_str());
  supervisor_thread.join();
  input_thread.join();
  if (g_desktop != nullptr) CloseDesktop(g_desktop);
  return 0;
}
