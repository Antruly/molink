// POSIX half of the crash-report contract: SIGSEGV, SIGABRT, SIGBUS, SIGILL
// and SIGFPE write `<config_dir>/crashdumps/crash-<pid>-<unix_ts>.txt` with the
// signal, the fault address, the process start time, the version and the raw
// backtrace frames, then exit(128+signal).
//
// The handler runs on a dedicated alternate stack (a stack overflow is a
// realistic SIGSEGV source) and only uses async-signal-safe calls: open /
// write / close / backtrace_symbols_fd / _exit.

#if !defined(_WIN32)

#include "platform/crash_backend.h"

#include <csignal>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>

#include "version.h"

namespace molink::platform::crash_backend {
namespace {

constexpr std::size_t kPathMax = 4096;
constexpr int kMaxFrames = 64;

// ---------------------------------------------------------------------------
// POSIX
// ---------------------------------------------------------------------------

char g_dump_dir[kPathMax] = {};
/// Double buffered, same reason as the Windows side: the maintenance thread
/// rewrites the inactive buffer and then publishes it with a sig_atomic_t.
char g_diag_paths[2][kPathMax] = {};
volatile sig_atomic_t g_diag_active = 0;
char g_started[64] = {};
volatile sig_atomic_t g_in_handler = 0;
/// Extra report section, e.g. the X11 connection table. Published once at
/// startup; the handler reads it as a plain pointer.
crash_section_writer volatile g_section = nullptr;

void append_cstr(char*& cursor, char* end, const char* text) {
  while (*text != '\0' && cursor < end) *cursor++ = *text++;
}

void append_int(char*& cursor, char* end, unsigned long long value) {
  char digits[24] = {};
  int count = 0;
  do {
    digits[count++] = static_cast<char>('0' + (value % 10));
    value /= 10;
  } while (value != 0);
  while (count > 0 && cursor < end) *cursor++ = digits[--count];
}

void append_signed_int(char*& cursor, char* end, long long value) {
  if (value < 0) {
    if (cursor < end) *cursor++ = '-';
    // Avoid overflow on LLONG_MIN.
    append_int(cursor, end,
               static_cast<unsigned long long>(-(value + 1)) + 1ull);
  } else {
    append_int(cursor, end, static_cast<unsigned long long>(value));
  }
}

void append_hex(char*& cursor, char* end, std::uintptr_t value) {
  static const char kDigits[] = "0123456789abcdef";
  char digits[2 * sizeof(std::uintptr_t)] = {};
  int count = 0;
  do {
    digits[count++] = kDigits[value & 0xf];
    value >>= 4;
  } while (value != 0);
  if (cursor < end) *cursor++ = '0';
  if (cursor < end) *cursor++ = 'x';
  while (count > 0 && cursor < end) *cursor++ = digits[--count];
}

const char* signal_name(int signal_number) {
  switch (signal_number) {
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGILL:
      return "SIGILL";
    case SIGFPE:
      return "SIGFPE";
    default:
      return "SIGUNKNOWN";
  }
}

void write_all(int fd, const char* data, std::size_t length) {
  std::size_t written = 0;
  while (written < length) {
    const ssize_t n = ::write(fd, data + written, length - written);
    if (n <= 0) return;
    written += static_cast<std::size_t>(n);
  }
}

/// Appends one line to the pre-resolved daily diagnostic file. diag() cannot
/// run in a signal handler (mutex + stdio); this is a plain O_APPEND write.
void append_diag_line(const char* line, std::size_t length) {
  const char* path = g_diag_paths[g_diag_active];
  if (path[0] == '\0') return;
  const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
  if (fd < 0) return;
  write_all(fd, line, length);
  ::close(fd);
}

void on_fatal_signal(int signal_number, siginfo_t* info, void*) {
  if (g_in_handler) _exit(128 + signal_number);
  g_in_handler = 1;

  // A second fault while writing the report must not re-enter (and corrupt)
  // it. Blocking everything also keeps a ctrl-alt-c-style secondary signal
  // from interrupting the file writes.
  sigset_t all_signals;
  sigfillset(&all_signals);
  sigprocmask(SIG_BLOCK, &all_signals, nullptr);

  const unsigned long long pid = static_cast<unsigned long long>(::getpid());
  const long long timestamp = static_cast<long long>(::time(nullptr));
  const std::uintptr_t fault_address =
      info != nullptr ? reinterpret_cast<std::uintptr_t>(info->si_addr) : 0;

  char path[kPathMax + 64] = {};
  bool have_path = false;
  if (g_dump_dir[0] != '\0') {
    char* cursor = path;
    char* end = path + sizeof(path) - 1;
    append_cstr(cursor, end, g_dump_dir);
    if (cursor < end) *cursor++ = '/';
    append_cstr(cursor, end, "crash-");
    append_int(cursor, end, pid);
    if (cursor < end) *cursor++ = '-';
    append_signed_int(cursor, end, timestamp);
    append_cstr(cursor, end, ".txt");
    *cursor = '\0';
    have_path = true;
  }

  int fd = -1;
  if (have_path) {
    fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  }

  int frame_count = 0;
  if (fd >= 0) {
    char line[256] = {};
    char* cursor = line;
    char* end = line + sizeof(line) - 1;

    append_cstr(cursor, end, "molink crash dump\n");
    append_cstr(cursor, end, "signal=");
    append_signed_int(cursor, end, signal_number);
    if (cursor < end) *cursor++ = ' ';
    append_cstr(cursor, end, signal_name(signal_number));
    if (cursor < end) *cursor++ = '\n';
    append_cstr(cursor, end, "addr=");
    append_hex(cursor, end, fault_address);
    if (cursor < end) *cursor++ = '\n';
    append_cstr(cursor, end, "pid=");
    append_int(cursor, end, pid);
    if (cursor < end) *cursor++ = '\n';
    append_cstr(cursor, end, "tid=");
    append_signed_int(cursor, end,
                      static_cast<long long>(::syscall(SYS_gettid)));
    if (cursor < end) *cursor++ = '\n';
    append_cstr(cursor, end, "started=");
    append_cstr(cursor, end, g_started);
    if (cursor < end) *cursor++ = '\n';
    append_cstr(cursor, end, "version=" MOLINK_VERSION "\n");
    write_all(fd, line, static_cast<std::size_t>(cursor - line));

    void* addresses[kMaxFrames] = {};
    frame_count = backtrace(addresses, kMaxFrames);
    if (frame_count < 0) frame_count = 0;

    cursor = line;
    end = line + sizeof(line) - 1;
    append_cstr(cursor, end, "frames=");
    append_signed_int(cursor, end, frame_count);
    if (cursor < end) *cursor++ = '\n';
    write_all(fd, line, static_cast<std::size_t>(cursor - line));

    // Raw addresses first: these are what a symbol-less build (or an address
    // captured before a mapping went away) can still be resolved from.
    for (int i = 0; i < frame_count; ++i) {
      cursor = line;
      end = line + sizeof(line) - 1;
      append_cstr(cursor, end, "frame");
      append_signed_int(cursor, end, i);
      if (cursor < end) *cursor++ = '=';
      append_hex(cursor, end,
                 reinterpret_cast<std::uintptr_t>(addresses[i]));
      if (cursor < end) *cursor++ = '\n';
      write_all(fd, line, static_cast<std::size_t>(cursor - line));
    }
    write_all(fd, "symbols:\n", 9);
    backtrace_symbols_fd(addresses, frame_count, fd);
    // Platform state that names the object the crash came from (the X11
    // connection table, for one). It writes to the same fd and must itself
    // stay async-signal-safe; see crash_backend.h.
    if (g_section != nullptr) g_section(fd);
    ::close(fd);
  }

  // The heartbeat: app.crash must not depend on diag() being usable here.
  {
    char line[kPathMax + 256] = {};
    char* cursor = line;
    char* end = line + sizeof(line) - 1;
    append_cstr(cursor, end, "app.crash signal=");
    append_signed_int(cursor, end, signal_number);
    append_cstr(cursor, end, " addr=");
    append_hex(cursor, end, fault_address);
    append_cstr(cursor, end, " dump=");
    if (have_path) {
      append_cstr(cursor, end, path);
    } else {
      append_cstr(cursor, end, "(none)");
    }
    if (cursor < end) *cursor++ = '\n';
    append_diag_line(line, static_cast<std::size_t>(cursor - line));
  }

  _exit(128 + signal_number);
}

void install_posix(const std::string& config_dir,
                   const std::string& diag_file) {
  if (!config_dir.empty()) {
    const std::filesystem::path directory =
        std::filesystem::path(config_dir) / "crashdumps";
    std::error_code ec;
    std::filesystem::create_directories(directory, ec);
    if (ec) {
      std::fprintf(stderr, "molink crash dump: cannot create %s: %s\n",
                   directory.string().c_str(), ec.message().c_str());
    } else {
      const std::string text = directory.string();
      const std::size_t copied = text.copy(g_dump_dir, kPathMax - 1);
      g_dump_dir[copied] = '\0';
    }
  }

  const std::time_t now = std::time(nullptr);
  std::tm tm_buf{};
  if (localtime_r(&now, &tm_buf) != nullptr) {
    std::strftime(g_started, sizeof(g_started), "%Y-%m-%dT%H:%M:%S%z",
                  &tm_buf);
  }

  set_diag_file(diag_file);

  // A stack overflow (a realistic SIGSEGV source) leaves no room to build the
  // report on the faulting stack; run the handler on a dedicated one.
  static char alternate_stack[64 * 1024] = {};
  stack_t stack{};
  stack.ss_sp = alternate_stack;
  stack.ss_size = sizeof(alternate_stack);
  stack.ss_flags = 0;
  if (sigaltstack(&stack, nullptr) != 0) {
    std::fprintf(stderr, "molink crash dump: sigaltstack failed\n");
  }

  struct sigaction action {};
  action.sa_sigaction = on_fatal_signal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_SIGINFO | SA_ONSTACK;
  const int signals[] = {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE};
  for (const int signal_number : signals) {
    if (sigaction(signal_number, &action, nullptr) != 0) {
      std::fprintf(stderr, "molink crash dump: cannot handle signal %d\n",
                   signal_number);
    }
  }
}

}  // namespace

void install(const std::string& config_dir, const std::string& diag_file) {
  install_posix(config_dir, diag_file);
}

void set_diag_file(const std::string& path) {
  const sig_atomic_t next = g_diag_active == 0 ? 1 : 0;
  const std::size_t copied = path.copy(g_diag_paths[next], kPathMax - 1);
  g_diag_paths[next][copied] = '\0';
  g_diag_active = next;
}

void set_crash_section(crash_section_writer writer) { g_section = writer; }

}  // namespace molink::platform::crash_backend

#endif  // !_WIN32
